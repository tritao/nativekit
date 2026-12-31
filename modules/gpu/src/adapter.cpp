#include "nativekit_gpu.h"
#include "nativekit_gpu_web.h"
#include "shader_table_bindings.h"
#include "shader_table_target.h"
#if defined(__APPLE__)
#include <TargetConditionals.h>
#endif
#include "nativekit_graphics.h"
#include "nativekit_sokol_api.h"
#include "nativekit_sokol_runtime.h"
#include "adapter_internal.h"
#include "headless_context.hpp"
#include "core/graphics_image_registry.h"
#include "core/executor.hpp"
#include "core/frame_backend.hpp"
#if defined(NKGPU_TESTING)
#include "testing.h"
#endif

#include "sokol_gfx.h"
#if defined(__EMSCRIPTEN__)
#include <emscripten/em_js.h>

EM_JS(int, nkgpu_exclusive_webgl_canvas, (), {
    const canvas = GLctx && GLctx.canvas;
    return canvas && canvas.hasAttribute && canvas.hasAttribute("data-nativekit-exclusive-webgl")
               ? 1
               : 0;
});

// The texture binding is put back, so Sokol's cache of it stays right.
EM_JS(void, nkgpu_upload_web_source, (uint32_t texture, uint32_t source, int width, int height), {
    const sources = Module["nkImageSources"];
    const bitmap = sources && sources[source];
    if (!bitmap || bitmap.width !== width || bitmap.height !== height)
        return;
    const previous = GLctx.getParameter(GLctx.TEXTURE_BINDING_2D);
    GLctx.bindTexture(GLctx.TEXTURE_2D, GL.textures[texture]);
    GLctx.texSubImage2D(GLctx.TEXTURE_2D, 0, 0, 0, GLctx.RGBA, GLctx.UNSIGNED_BYTE, bitmap);
    GLctx.bindTexture(GLctx.TEXTURE_2D, previous);
});
#endif

#include <algorithm>
#include <atomic>
#include <array>
#include <cassert>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <deque>
#include <limits>
#include <type_traits>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <utility>
#include <vector>

/**
 * GPU buffers the process may hold at once, across every renderer. NativeKit's
 * handle table and Sokol's buffer pool share this capacity.
 */
#ifndef NKGPU_BUFFER_CAPACITY
#define NKGPU_BUFFER_CAPACITY 32768
#endif
constexpr size_t kBufferPoolSize = NKGPU_BUFFER_CAPACITY;
static_assert(kBufferPoolSize > 0 && kBufferPoolSize <= 0xffff);

/**
 * Sampled/render-target/storage images the process may hold at once. A scene
 * of textured glTF characters needs several images per character (base
 * color, normal, metallic-roughness, emissive, occlusion, ...), so this must
 * comfortably clear Sokol's old default of 128. NativeKit's handle table and
 * Sokol's image pool share this capacity.
 */
constexpr size_t kImagePoolSize = 4096;

/**
 * Samplers the process may hold at once. NativeKit does not deduplicate
 * samplers, so a scene that gives every texture its own filter/wrap
 * combination needs one sampler per image; size this pool the same as the
 * image pool. NativeKit's handle table and Sokol's sampler pool share this
 * capacity.
 */
constexpr size_t kSamplerPoolSize = kImagePoolSize;

/**
 * Sokol views the process may hold at once. Every sampled image needs one
 * texture view (kImagePoolSize worth), a render-target or depth/stencil
 * image needs one to three more (color, resolve, depth) view slots, a
 * storage image needs one, and a storage buffer needs one. Most images in a
 * realistic scene are plain sampled textures, with only a handful used as
 * render targets or storage, so double the image capacity to leave headroom
 * for attachment and storage-buffer views without tracking every combination
 * exactly. NativeKit does not keep its own view handle table -- views are
 * embedded fields on Image/Buffer -- so only Sokol's view pool needs sizing.
 */
constexpr size_t kViewPoolSize = kImagePoolSize * 2;

/**
 * Shaders the process may hold at once. A large material library compiles
 * many shader variants (feature-flag combinations, skinned vs. static,
 * etc.), well beyond Sokol's old default of 32. NativeKit's handle table and
 * Sokol's shader pool share this capacity.
 */
constexpr size_t kShaderPoolSize = 512;

/**
 * Pipelines the process may hold at once. Pipelines multiply faster than
 * shaders -- every unique combination of shader, vertex layout, blend, depth
 * and cull state needs its own -- so this stays well above Sokol's old
 * default of 64. NativeKit's handle table and Sokol's pipeline pool share
 * this capacity.
 */
constexpr size_t kPipelinePoolSize = 2048;

enum Kind : uint32_t {
    RendererKind = 1,
    BufferKind,
    ShaderKind,
    PipelineKind,
    BufferBuilderKind,
    PipelineBuilderKind,
    ShaderBuilderKind,
    UniformBuilderKind,
    ImageKind,
    ImageBuilderKind,
    SamplerKind,
    BatchKind,
    ReadbackKind,
    TimestampKind
};
using Handle = uint32_t;

enum class RendererState : uint8_t {
    Ready,
    FrameActive,
    Lost,
};

template <class T, Kind K, size_t N, bool Expandable = false> struct Pool {
    struct Slot {
        uint16_t generation = 1;
        bool active = false;
        /* Retained by at least one batch. A pinned slot keeps its value and its
           generation so retained handles still resolve, and is never reused. */
        uint32_t pins = 0;
        bool retired = false;
        /* Generation space is finite. Once the last representable generation
           has been destroyed, the slot must never identify a new resource. */
        bool generation_exhausted = false;
        T value{};
    };
    std::vector<Slot> slots;

    // Buffer slots are hot. Rotate free slots to spread generation wear.
    struct FreeBuffers {
        std::deque<uint32_t> indices;
        size_t used = 0, peak = 0;
    };
    struct Empty {};
    [[no_unique_address]] std::conditional_t<K == BufferKind, FreeBuffers, Empty> buffers;
    Pool() : slots(N) {
        if constexpr (K == BufferKind)
            for (uint32_t i = 0; i < N; ++i)
                buffers.indices.push_back(i);
    }
    void recycle(Slot &s) {
        if constexpr (K == BufferKind) {
            --buffers.used;
            if (!s.generation_exhausted)
                buffers.indices.push_back(static_cast<uint32_t>(&s - slots.data()));
        }
    }

    template <class U> Handle add(U &&value) {
        if constexpr (K == BufferKind) {
            if (buffers.indices.empty())
                return 0;
            const auto i = buffers.indices.front();
            buffers.indices.pop_front();
            buffers.peak = std::max(buffers.peak, ++buffers.used);
            auto &slot = slots[i];
            slot.value = std::forward<U>(value);
            slot.active = true;
            return (uint32_t(K) << 28) | (uint32_t(slot.generation) << 16) | (i + 1);
        }
        for (uint32_t i = 0; i < slots.size(); ++i)
            /* A retired slot still holds backend objects awaiting release. */
            if (!slots[i].active && !slots[i].pins && !slots[i].retired &&
                !slots[i].generation_exhausted) {
                slots[i].value = std::forward<U>(value);
                slots[i].active = true;
                slots[i].retired = false;
                return (uint32_t(K) << 28) | (uint32_t(slots[i].generation) << 16) | (i + 1);
            }
        if constexpr (Expandable) {
            /* Handles have a 16-bit slot field; grow while another
             * representable slot is available. */
            if (slots.size() < 0xFFFFu) {
                slots.emplace_back();
                auto &slot = slots.back();
                slot.value = std::forward<U>(value);
                slot.active = true;
                return (uint32_t(K) << 28) | (uint32_t(slot.generation) << 16) |
                       static_cast<uint32_t>(slots.size());
            }
        }
        return 0;
    }
    Slot *get(Handle h) {
        uint32_t encoded = h & 0xFFFF, generation = (h >> 16) & 0xFFF;
        if ((h >> 28) != K || !encoded || encoded > slots.size() || !generation)
            return nullptr;
        Slot &s = slots[encoded - 1];
        return s.active && s.generation == generation ? &s : nullptr;
    }
    Slot *get_retained(Handle h) {
        uint32_t encoded = h & 0xFFFF, generation = (h >> 16) & 0xFFF;
        if ((h >> 28) != K || !encoded || encoded > slots.size() || !generation)
            return nullptr;
        Slot &s = slots[encoded - 1];
        return (s.active || s.pins) && s.generation == generation ? &s : nullptr;
    }
    void advance_generation(Slot &s) {
        if (s.generation == 0xFFF) {
            s.generation_exhausted = true;
            return;
        }
        ++s.generation;
    }
    void remove(Slot &s) {
        s.active = false;
        if (s.pins) {
            /* The caller's handle is dead, but retained handles keep resolving. */
            s.retired = true;
            return;
        }
        s.retired = false;
        advance_generation(s);
        s.value = T{};
        recycle(s);
    }
    /* Final release of a retired slot once its last pin is gone. */
    void release(Slot &s) {
        s.active = false;
        s.retired = false;
        s.pins = 0;
        advance_generation(s);
        s.value = T{};
        recycle(s);
    }
};

struct Renderer {
#if defined(__EMSCRIPTEN__)
    bool exclusive_webgl = false;
    int8_t exclusive_webgl_attr = -1;
#endif
    nk_surface surface = 0;
    nk_gpu_headless_context *headless = nullptr;
    const nk_sokol_api *api = nullptr;
    nk_graphics_api graphics_api = 0;
    nk_graphics_device device{};
    uint64_t native_device = 0;
    uint64_t native_context = 0;
    uint32_t context_generation = 0;
    nk_surface_frame_target context_target{};
    bool has_context_target = false;
    sg_bindings bindings{};
    RendererState state = RendererState::Ready;
    bool in_pass = false;
    bool compute_pass = false;
    bool indirect_barrier = false;
    bool copy_pass = false;
    int32_t pass_width = 0;
    int32_t pass_height = 0;
    uint32_t pass_color_count = 0;
    std::array<sg_pixel_format, NKGPU_MAX_COLOR_ATTACHMENTS> pass_color_formats{};
    sg_pixel_format pass_depth_format = SG_PIXELFORMAT_NONE;
    uint32_t pass_sample_count = 1;
    sg_pixel_format surface_color_format = SG_PIXELFORMAT_RGBA8;
    sg_pixel_format surface_depth_format = SG_PIXELFORMAT_DEPTH_STENCIL;
    uint64_t frames = 0;
    uint64_t passes = 0;
    uint64_t draw_calls = 0;
    uint64_t upload_bytes = 0;
    uint64_t resource_creations = 0;
    uint64_t resource_destructions = 0;
    uint64_t surface_recreations = 0;
    uint64_t device_losses = 0;
    uint64_t failed_allocations = 0;
    nk_surface_frame_target frame_target{};
    bool has_frame_target = false;
    /* Frame timing (nkgpu_set_frame_timing): the active frame's backend query, the ended queries
       oldest first while their results are pending, and the newest result. */
    bool frame_timing = false;
    uint32_t frame_query = 0;
    std::array<uint32_t, 4> timing_pending{};
    uint32_t timing_pending_count = 0;
    uint64_t timed_frames = 0;
    uint64_t last_frame_gpu_nanoseconds = 0;
#if defined(NKGPU_TESTING)
    uint64_t test_frames_before_loss = UINT64_MAX;
#endif
};
struct Buffer {
    Handle owner = 0;
    sg_buffer object{};
    uint32_t size = 0;
    bool stream = false;
    nkgpu_buffer_usage usage = NKGPU_BUFFER_VERTEX;
    bool dynamic_update = false;
    bool has_update_frame = false;
    uint64_t last_update_frame = 0;
    std::vector<uint8_t> pixels;
    sg_view storage_view{};
};
struct Shader {
    Handle owner = 0;
    sg_shader object{};
    nkgpu_shader_language language = NKGPU_SHADERLANGUAGE_GLSL;
};
struct Pipeline {
    Handle owner = 0;
    sg_pipeline object{};
    Handle shader = 0;
    sg_pipeline_desc desc{};
};
struct BufferBuilder {
    Handle owner = 0;
    uint8_t *data = nullptr;
    uint32_t size = 0;
    nkgpu_buffer_usage usage = NKGPU_BUFFER_VERTEX;
};
struct PipelineBuilder {
    Handle owner = 0;
    Handle shader = 0;
    sg_pipeline_desc desc{};
};
struct ShaderBuilder {
    Handle owner = 0;
    nkgpu_shader_language language = NKGPU_SHADERLANGUAGE_GLSL;
    sg_shader_desc desc{};
    std::string vertex_source;
    std::string fragment_source;
    std::string compute_source;
    std::array<std::array<std::string, SG_MAX_UNIFORMBLOCK_MEMBERS>, SG_MAX_UNIFORMBLOCK_BINDSLOTS>
        uniform_names;
    std::array<std::string, SG_MAX_TEXTURE_SAMPLER_PAIRS> texture_names;
    std::array<std::string, SG_MAX_VERTEX_ATTRIBUTES> glsl_attribute_names;
    std::array<std::string, SG_MAX_VERTEX_ATTRIBUTES> hlsl_semantic_names;
    std::array<uint32_t, SG_MAX_VERTEX_ATTRIBUTES> hlsl_semantic_indices{};
};
struct UniformBuilder {
    Handle owner = 0;
    uint8_t *data = nullptr;
    uint32_t size = 0;
};
struct Image {
    Handle owner = 0;
    sg_image object{};
    sg_view view{};
    uint32_t width = 0;
    uint32_t height = 0;
    nkgpu_image_format format = NKGPU_IMAGEFORMAT_RGBA8;
    nkgpu_image_usage usage = NKGPU_IMAGE_SAMPLED;
    nkgpu_image_type type = NKGPU_IMAGETYPE_2D;
    uint32_t mip_count = 1;
    uint32_t sample_count = 1;
    uint32_t layer_count = 1;
    bool dynamic_update = false;
    bool external = false;
    nk_graphics_image external_image{};
    std::vector<uint8_t> pixels;
    sg_view storage_image{};
    sg_view color_attachment{};
    sg_view resolve_attachment{};
    sg_view depth_attachment{};
};
struct ImageBuilder {
    Handle owner = 0;
    uint8_t *data = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
};
struct Readback {
    Handle owner = 0;
    uint32_t native = 0;
    uint32_t size = 0;
    uint32_t row_pitch = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    bool buffer = false;
};
struct Timestamp {
    Handle owner = 0;
    uint32_t native = 0;
    bool ended = false;
    std::string label;
};
struct Sampler {
    Handle owner = 0;
    sg_sampler object{};
};
/* One recorded pass and the packed command records that run inside it. */
struct BatchPass {
    uint32_t kind = 0;
    uint32_t clear = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    nkgpu_render_pass_desc render_pass{};
    std::vector<uint8_t> commands;
};
/* A resource handle pinned by a batch, addressed by pool kind and slot. */
struct RetainedResource {
    uint32_t kind = 0;
    uint32_t slot = 0;
};
struct Batch {
    Handle owner = 0;
    std::vector<BatchPass> passes;
    std::vector<RetainedResource> retained;
    /* External graphics images are retained through the core handle. */
    std::vector<uint32_t> retained_images;
    bool sealed = false;
    uint32_t frame_steps = 0;
    bool client_released = false;
};

static Pool<Renderer, RendererKind, 8> renderer_pool;
static Pool<Buffer, BufferKind, kBufferPoolSize> buffer_pool;
static Pool<Shader, ShaderKind, kShaderPoolSize> shader_pool;
static Pool<Pipeline, PipelineKind, kPipelinePoolSize> pipeline_pool;
static Pool<BufferBuilder, BufferBuilderKind, 16> buffer_builder_pool;
static Pool<PipelineBuilder, PipelineBuilderKind, 16> pipeline_builder_pool;
static Pool<ShaderBuilder, ShaderBuilderKind, 16> shader_builder_pool;
static Pool<UniformBuilder, UniformBuilderKind, 16, true> uniform_builder_pool;
static Pool<Image, ImageKind, kImagePoolSize> image_pool;
static Pool<ImageBuilder, ImageBuilderKind, 16> image_builder_pool;
static Pool<Sampler, SamplerKind, kSamplerPoolSize> sampler_pool;
static Pool<Batch, BatchKind, 64> batch_pool;
static std::mutex batch_submission_mutex;
static Pool<Readback, ReadbackKind, 128> readback_pool;
static Pool<Timestamp, TimestampKind, 128> timestamp_pool;
static Handle active_renderer = 0;
static Handle selected_renderer = 0;
static const nk_sokol_api *selected_api = nullptr;
static char error_message[256];
static nkgpu_result fail(nkgpu_result code, const char *format, ...);

#if defined(__APPLE__)
extern "C" void *objc_autoreleasePoolPush(void);
extern "C" void objc_autoreleasePoolPop(void *pool);
#endif

/*
 * Sokol's Metal backend autoreleases each frame's command buffer, encoders and
 * render-pass descriptors and holds them only through the autorelease pool, so
 * a frame must run inside one. A descriptor keeps its attachments alive, so
 * every offscreen target and drawable a frame drew into stayed allocated until
 * the pool drained. The threads that draw (nk.render, a host thread) have no
 * run loop to drain one: GPU memory grew with every frame and never came back.
 * The adapter therefore drains a pool around each frame, from its begin to the
 * commit that releases Sokol's last reference. Only one frame is active at a
 * time, so one pool suffices; it is popped only on the thread that pushed it.
 *
 * pump_events (src/macos/nativekit_osx.mm) dispatches inside its own
 * @autoreleasepool, so a frame run inline from an event callback must begin
 * and end inside that one callback: a frame that began inside that scope and
 * ended after it drained would pop a stale pool.
 */
#if defined(__APPLE__)
static void *frame_autorelease_pool = nullptr;
static std::thread::id frame_autorelease_thread;
#endif

static void open_frame_autorelease_pool() {
#if defined(__APPLE__)
    if (frame_autorelease_pool)
        return;
    frame_autorelease_pool = objc_autoreleasePoolPush();
    frame_autorelease_thread = std::this_thread::get_id();
#endif
}

static void close_frame_autorelease_pool() {
#if defined(__APPLE__)
    if (!frame_autorelease_pool)
        return;
    if (frame_autorelease_thread == std::this_thread::get_id()) {
        objc_autoreleasePoolPop(frame_autorelease_pool);
    } else {
        /* NativeKit has no logging facility of its own; the module reports
         * through stderr, as its Sokol logger does. Once, not per frame. */
        static bool reported = false;
        if (!reported) {
            reported = true;
            fprintf(stderr,
                    "nativekit gpu: a frame's autorelease pool was closed on a different thread "
                    "from the one that opened it; the pool is forgotten and its objects leak\n");
        }
#if !defined(NDEBUG)
        assert(!"a frame's autorelease pool must close on the thread that opened it");
#endif
    }
    frame_autorelease_pool = nullptr;
#endif
}

#if defined(NKGPU_TESTING)
static bool fail_next_image_creation = false;
static bool fail_next_buffer_creation = false;
static bool fail_next_present = false;
static std::atomic_bool forbid_surface_target_queries = false;
#endif

static bool renderer_is_active(const Renderer &renderer) {
    return renderer.state == RendererState::FrameActive;
}

static bool target_device_matches_renderer(const Renderer &renderer,
                                           const nk_surface_frame_target &target) {
    if (target.api != renderer.graphics_api)
        return false;
    if (target.native_device && renderer.native_device)
        return target.native_device == renderer.native_device;
    return target.device.id == renderer.device.id;
}

static bool target_context_matches_renderer(const Renderer &renderer,
                                            const nk_surface_frame_target &target) {
    if (renderer.graphics_api != NK_GRAPHICS_OPENGL &&
        renderer.graphics_api != NK_GRAPHICS_OPENGL_ES)
        return true;
    if (renderer.native_context && target.native_context &&
        target.native_context != renderer.native_context)
        return false;
    if (renderer.context_generation && target.reserved[0] != renderer.context_generation)
        return false;
    return true;
}

static bool target_matches_renderer(const Renderer &renderer,
                                    const nk_surface_frame_target &target) {
    return target_device_matches_renderer(renderer, target) &&
           target_context_matches_renderer(renderer, target);
}

static bool surface_loss_preserves_context(const Renderer &renderer) {
    /* Backends that track context generations (e.g. Android EGL) keep the graphics
       context alive across transient window/surface destruction. Real context loss is
       detected when the backend recreates the context and advances context_generation
       (or changes native_context), checked by target_context_matches_renderer(). */
    return (renderer.graphics_api == NK_GRAPHICS_OPENGL ||
            renderer.graphics_api == NK_GRAPHICS_OPENGL_ES) &&
           renderer.context_generation != 0;
}

static void mark_renderer_lost(Handle handle, Renderer &renderer) {
    if (renderer.state == RendererState::Lost)
        return;
    renderer.state = RendererState::Lost;
    renderer.in_pass = false;
    renderer.compute_pass = false;
    renderer.copy_pass = false;
    renderer.pass_width = 0;
    renderer.pass_height = 0;
    renderer.bindings = {};
    ++renderer.device_losses;
    if (active_renderer == handle) {
        active_renderer = 0;
        close_frame_autorelease_pool();
    }
}

static nkgpu_result renderer_live(Handle, Renderer *renderer) {
    if (!renderer)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (renderer->state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    return NKGPU_OK;
}

static void record_resource_created(Handle owner, uint64_t uploaded = 0) {
    if (auto *renderer = renderer_pool.get(owner)) {
        ++renderer->value.resource_creations;
        renderer->value.upload_bytes += uploaded;
    }
}

static void record_resource_destroyed(Handle owner) {
    if (auto *renderer = renderer_pool.get(owner))
        ++renderer->value.resource_destructions;
}

static void record_allocation_failure(Handle owner) {
    if (auto *renderer = renderer_pool.get(owner))
        ++renderer->value.failed_allocations;
}

#if defined(NKGPU_TESTING)
static bool consume_image_creation_failure(Handle owner) {
    if (!fail_next_image_creation)
        return false;
    fail_next_image_creation = false;
    record_allocation_failure(owner);
    return true;
}

static bool consume_buffer_creation_failure(Handle owner) {
    if (!fail_next_buffer_creation)
        return false;
    fail_next_buffer_creation = false;
    record_allocation_failure(owner);
    return true;
}
#else
static bool consume_image_creation_failure(Handle) {
    return false;
}
static bool consume_buffer_creation_failure(Handle) {
    return false;
}
#endif

static const sg_api *runtime_gfx() {
    return selected_api ? selected_api->gfx : nullptr;
}

static nk_result get_surface_frame_target(nk_surface surface, nk_surface_frame_target *target) {
#if defined(NKGPU_TESTING)
    if (forbid_surface_target_queries.load(std::memory_order_acquire))
        return NK_ERROR_UNKNOWN;
#endif
    return nk_surface_get_frame_target(surface, target);
}

static bool make_renderer_surface_current(const Renderer &renderer) {
    if (renderer.headless) {
        char err[256]{};
        return nk_gpu_headless_make_current(renderer.headless, err, sizeof(err));
    }
    if (nk::core::render_executor_physical() && nk_executor_is_current(NK_EXECUTOR_RENDER) &&
        renderer.has_context_target)
        return nkgpu_bind_frame_target(&renderer.context_target) == NKGPU_OK;
    if (nk_surface_make_current(renderer.surface) != NK_OK)
        return false;
    nk_surface_frame_target target{};
    target.struct_size = sizeof(target);
    return get_surface_frame_target(renderer.surface, &target) == NK_OK &&
           target_matches_renderer(renderer, target);
}

static nkgpu_result activate_renderer(Handle handle,
                                      const nk_surface_frame_target *provided_target = nullptr) {
    auto *slot = renderer_pool.get(handle);
    if (!slot)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (slot->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    if (active_renderer && active_renderer != handle)
        return fail(NKGPU_ERROR_WRONG_STATE, "another renderer has an active frame");
    const bool context_backend = slot->value.graphics_api == NK_GRAPHICS_OPENGL ||
                                 slot->value.graphics_api == NK_GRAPHICS_OPENGL_ES;
    if (slot->value.headless) {
        if (!renderer_is_active(slot->value) && context_backend) {
            char err[256]{};
            if (!nk_gpu_headless_make_current(slot->value.headless, err, sizeof(err)))
                return fail(NKGPU_ERROR_UNKNOWN, "headless current: %s", err);
        }
        selected_renderer = handle;
        selected_api = slot->value.api;
        return NKGPU_OK;
    }
    const bool render_owned_context =
        nk::core::render_executor_physical() && nk_executor_is_current(NK_EXECUTOR_RENDER);
    if (!provided_target && render_owned_context && context_backend &&
        !renderer_is_active(slot->value) && slot->value.has_context_target) {
        const nkgpu_result bound = nkgpu_bind_frame_target(&slot->value.context_target);
        if (bound != NKGPU_OK) {
            if (bound == NKGPU_ERROR_DEVICE_LOST && !surface_loss_preserves_context(slot->value))
                mark_renderer_lost(handle, slot->value);
            return bound;
        }
    }
    if (!provided_target && !renderer_is_active(slot->value) && context_backend &&
        !render_owned_context) {
        const nk_result current = nk_surface_make_current(slot->value.surface);
        if (current != NK_OK) {
            if (current == NK_ERROR_SURFACE_LOST) {
                if (!surface_loss_preserves_context(slot->value))
                    mark_renderer_lost(handle, slot->value);
                return fail(NKGPU_ERROR_DEVICE_LOST, "current: %s", nk_last_error());
            }
            return fail(NKGPU_ERROR_UNKNOWN, "current: %s", nk_last_error());
        }
    }
    nk_surface_frame_target target =
        provided_target
            ? *provided_target
            : (slot->value.has_frame_target ? slot->value.frame_target : nk_surface_frame_target{});
    if (!provided_target && !slot->value.has_frame_target)
        target.struct_size = sizeof(target);
    const bool target_available =
        provided_target || slot->value.has_frame_target ||
        (!render_owned_context && get_surface_frame_target(slot->value.surface, &target) == NK_OK);
    if (target_available && target.device.id && !target_matches_renderer(slot->value, target)) {
        ++slot->value.surface_recreations;
        mark_renderer_lost(handle, slot->value);
        return fail(NKGPU_ERROR_DEVICE_LOST,
                    "surface graphics device changed; recreate the GPU renderer");
    }
    selected_renderer = handle;
    selected_api = slot->value.api;
    return NKGPU_OK;
}

/* ---- frame timing: one backend timestamp around each frame, read back a few frames later ---- */

static const nk_sokol_transfer_api *frame_timing_api(const Renderer &renderer) {
    const nk_sokol_transfer_api *transfer = renderer.api ? renderer.api->transfer : nullptr;
    if (!transfer || !transfer->timestamp_supported || !transfer->timestamp_supported() ||
        !transfer->timestamp_begin || !transfer->timestamp_end || !transfer->timestamp_status ||
        !transfer->timestamp_elapsed_ns)
        return nullptr;
    return transfer;
}

/* Takes the results that have arrived, oldest first, so the newest result is the last frame
 * measured. */
static void collect_frame_timing(Renderer &renderer) {
    const nk_sokol_transfer_api *transfer = frame_timing_api(renderer);
    uint32_t done = 0;
    if (!transfer)
        return;
    while (done < renderer.timing_pending_count) {
        const uint32_t query = renderer.timing_pending[done];
        const uint32_t state = transfer->timestamp_status(query);
        if (state == NKGPU_TIMESTAMP_PENDING)
            break;
        if (state == NKGPU_TIMESTAMP_READY) {
            renderer.last_frame_gpu_nanoseconds = transfer->timestamp_elapsed_ns(query);
            ++renderer.timed_frames;
        }
        if (transfer->timestamp_destroy)
            transfer->timestamp_destroy(query);
        ++done;
    }
    for (uint32_t index = done; index < renderer.timing_pending_count; ++index)
        renderer.timing_pending[index - done] = renderer.timing_pending[index];
    renderer.timing_pending_count -= done;
}

/* Opens the frame's interval, after the frame is active. A frame finds every slot pending only when
   the GPU runs more frames behind than there are slots, and goes untimed. */
static void begin_frame_timing(Renderer &renderer) {
    /* Results still arriving after timing was turned off are taken, which releases their queries.
     */
    if (renderer.timing_pending_count)
        collect_frame_timing(renderer);
    if (!renderer.frame_timing)
        return;
    const nk_sokol_transfer_api *transfer = frame_timing_api(renderer);
    if (transfer && renderer.timing_pending_count < renderer.timing_pending.size())
        renderer.frame_query = transfer->timestamp_begin();
}

/* Closes the frame's interval before the frame is committed. */
static void end_frame_timing(Renderer &renderer) {
    if (!renderer.frame_query)
        return;
    const nk_sokol_transfer_api *transfer = frame_timing_api(renderer);
    if (transfer && transfer->timestamp_end(renderer.frame_query))
        renderer.timing_pending[renderer.timing_pending_count++] = renderer.frame_query;
    else if (transfer && transfer->timestamp_destroy)
        transfer->timestamp_destroy(renderer.frame_query);
    renderer.frame_query = 0;
}

static void release_frame_timing(Renderer &renderer, bool backend_available) {
    const nk_sokol_transfer_api *transfer = renderer.api ? renderer.api->transfer : nullptr;
    if (backend_available && transfer && transfer->timestamp_destroy) {
        if (renderer.frame_query)
            transfer->timestamp_destroy(renderer.frame_query);
        for (uint32_t index = 0; index < renderer.timing_pending_count; ++index)
            transfer->timestamp_destroy(renderer.timing_pending[index]);
    }
    renderer.frame_query = 0;
    renderer.timing_pending_count = 0;
}

static void reset_frame_state(Renderer &renderer) {
#if defined(__EMSCRIPTEN__)
    // Sokol already tracks the GL state it changes. Only reuse it across frames when
    // this canvas explicitly excludes other GL users and the runtime has one renderer.
    if (renderer.exclusive_webgl_attr < 0)
        renderer.exclusive_webgl_attr = nkgpu_exclusive_webgl_canvas() != 0 ? 1 : 0;
    bool exclusive = renderer.exclusive_webgl_attr != 0;
    for (const auto &slot : renderer_pool.slots) {
        if (slot.active && &slot.value != &renderer) {
            exclusive = false;
            break;
        }
    }
    const bool reuse = exclusive && renderer.exclusive_webgl;
    renderer.exclusive_webgl = exclusive;
    if (reuse)
        return;
#endif
    renderer.api->gfx->reset_state_cache();
}

static nkgpu_result begin_frame_with_target(Handle handle, const nk_surface_frame_target &target) {
    auto *slot = renderer_pool.get(handle);
    if (!slot)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (slot->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    if (slot->value.state != RendererState::Ready || active_renderer)
        return fail(NKGPU_ERROR_WRONG_STATE, "a renderer frame is already active");
    if (target.width <= 0 || target.height <= 0 ||
        !target_device_matches_renderer(slot->value, target))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "frame target does not belong to the renderer");
    if (!target_context_matches_renderer(slot->value, target)) {
        ++slot->value.surface_recreations;
        mark_renderer_lost(handle, slot->value);
        return fail(NKGPU_ERROR_DEVICE_LOST,
                    "surface graphics context changed; recreate the GPU renderer");
    }
    const bool context_backend =
        target.api == NK_GRAPHICS_OPENGL || target.api == NK_GRAPHICS_OPENGL_ES;
    if (context_backend) {
        const nkgpu_result bound = nkgpu_bind_frame_target(&target);
        if (bound != NKGPU_OK) {
            if (bound == NKGPU_ERROR_DEVICE_LOST && !surface_loss_preserves_context(slot->value))
                mark_renderer_lost(handle, slot->value);
            return bound;
        }
    }
    const nkgpu_result activated = activate_renderer(handle, &target);
    if (activated != NKGPU_OK)
        return activated;
    reset_frame_state(slot->value);
    slot->value.frame_target = target;
    slot->value.has_frame_target = true;
    if (!slot->value.native_context && target.native_context)
        slot->value.native_context = target.native_context;
    if (!slot->value.context_generation && target.reserved[0])
        slot->value.context_generation = target.reserved[0];
    slot->value.context_target = target;
    slot->value.context_target.frame = NK_INVALID_HANDLE;
    slot->value.context_target.native_target = 0;
    slot->value.context_target.native_depth_stencil_target = 0;
    slot->value.has_context_target = target.native_context != 0;
    slot->value.state = RendererState::FrameActive;
    slot->value.in_pass = false;
    slot->value.compute_pass = false;
    slot->value.copy_pass = false;
    slot->value.bindings = {};
    active_renderer = handle;
    open_frame_autorelease_pool();
    begin_frame_timing(slot->value);
    return NKGPU_OK;
}

static nkgpu_result require_idle_renderer(Handle handle) {
    auto *slot = renderer_pool.get(handle);
    if (!slot)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (slot->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    if (slot->value.in_pass || (active_renderer && active_renderer != handle))
        return fail(NKGPU_ERROR_WRONG_STATE, "GPU resources can only change between render passes");
    return NKGPU_OK;
}

static nkgpu_result require_streaming_resource_access(Handle handle) {
    auto *slot = renderer_pool.get(handle);
    if (!slot)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (slot->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    if (active_renderer && active_renderer != handle)
        return fail(NKGPU_ERROR_WRONG_STATE, "another renderer has an active frame");
    return NKGPU_OK;
}

static nkgpu_result require_active_frame(Handle handle) {
    auto *slot = renderer_pool.get(handle);
    if (!slot)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (slot->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    if (!renderer_is_active(slot->value) || active_renderer != handle)
        return fail(NKGPU_ERROR_WRONG_STATE, "operation requires an active frame");
    return NKGPU_OK;
}

static nkgpu_result require_active_pass(Handle handle) {
    auto *slot = renderer_pool.get(handle);
    if (!slot)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (slot->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    if (!renderer_is_active(slot->value) || !slot->value.in_pass || active_renderer != handle)
        return fail(NKGPU_ERROR_WRONG_STATE, "operation requires an active render pass");
    return NKGPU_OK;
}

static nkgpu_result prepare_resource_destroy(Handle handle, bool &backend_available) {
    auto *slot = renderer_pool.get(handle);
    if (!slot)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (active_renderer && active_renderer != handle)
        return fail(NKGPU_ERROR_WRONG_STATE, "another renderer has an active frame");
    if (slot->value.state == RendererState::Lost) {
        backend_available = make_renderer_surface_current(slot->value);
        if (backend_available) {
            selected_renderer = handle;
            selected_api = slot->value.api;
        }
        return NKGPU_OK;
    }
    const nkgpu_result idle = require_idle_renderer(handle);
    if (idle != NKGPU_OK)
        return idle;
    const nkgpu_result activated = activate_renderer(handle);
    if (activated != NKGPU_OK) {
        backend_available = false;
        return NKGPU_OK;
    }
    backend_available = true;
    return NKGPU_OK;
}

#define sg_apply_bindings(...) (runtime_gfx()->apply_bindings(__VA_ARGS__))
#define sg_apply_pipeline(...) (runtime_gfx()->apply_pipeline(__VA_ARGS__))
#define sg_apply_scissor_rect(...) (runtime_gfx()->apply_scissor_rect(__VA_ARGS__))
#define sg_apply_uniforms(...) (runtime_gfx()->apply_uniforms(__VA_ARGS__))
#define sg_append_buffer(...) (runtime_gfx()->append_buffer(__VA_ARGS__))
#define sg_begin_pass(...) (runtime_gfx()->begin_pass(__VA_ARGS__))
#define sg_commit(...) (runtime_gfx()->commit(__VA_ARGS__))
#define sg_destroy_buffer(...) (runtime_gfx()->destroy_buffer(__VA_ARGS__))
#define sg_destroy_image(...) (runtime_gfx()->destroy_image(__VA_ARGS__))
#define sg_destroy_pipeline(...) (runtime_gfx()->destroy_pipeline(__VA_ARGS__))
#define sg_destroy_sampler(...) (runtime_gfx()->destroy_sampler(__VA_ARGS__))
#define sg_destroy_shader(...) (runtime_gfx()->destroy_shader(__VA_ARGS__))
#define sg_destroy_view(...) (runtime_gfx()->destroy_view(__VA_ARGS__))
#define sg_dispatch(...) (selected_api->dispatch(__VA_ARGS__))
#define sg_draw(...) (runtime_gfx()->draw(__VA_ARGS__))
#define sg_draw_ex(...) (selected_api->draw_ex(__VA_ARGS__))
#define sg_end_pass(...) (runtime_gfx()->end_pass(__VA_ARGS__))
#define sg_make_buffer(...) (runtime_gfx()->make_buffer(__VA_ARGS__))
#define sg_make_image(...) (runtime_gfx()->make_image(__VA_ARGS__))
#define sg_make_pipeline(...) (runtime_gfx()->make_pipeline(__VA_ARGS__))
#define sg_make_sampler(...) (runtime_gfx()->make_sampler(__VA_ARGS__))
#define sg_make_shader(...) (runtime_gfx()->make_shader(__VA_ARGS__))
#define sg_make_view(...) (runtime_gfx()->make_view(__VA_ARGS__))
#define sg_query_buffer_state(...) (runtime_gfx()->query_buffer_state(__VA_ARGS__))
#define sg_query_image_state(...) (runtime_gfx()->query_image_state(__VA_ARGS__))
#define sg_query_pipeline_state(...) (runtime_gfx()->query_pipeline_state(__VA_ARGS__))
#define sg_query_sampler_state(...) (runtime_gfx()->query_sampler_state(__VA_ARGS__))
#define sg_query_shader_state(...) (runtime_gfx()->query_shader_state(__VA_ARGS__))
#define sg_query_view_state(...) (runtime_gfx()->query_view_state(__VA_ARGS__))
#define sg_update_buffer(...) (selected_api->update_buffer(__VA_ARGS__))

static const nk_sokol_api *api_for_graphics_api(nk_graphics_api api,
                                                nk_surface surface = NK_INVALID_HANDLE) {
#if defined(NK_SOKOL_MULTI_CONTEXT)
    static nk_surface primary_runtime_surface = NK_INVALID_HANDLE;
#endif
    const nk_sokol_api *runtime = nullptr;
#if defined(NK_SOKOL_RUNTIME_MATRIX)
    switch (api) {
    case NK_GRAPHICS_OPENGL:
        runtime = nk_sokol_glcore_get_api();
        break;
    case NK_GRAPHICS_OPENGL_ES:
        runtime = nk_sokol_gles3_get_api();
        break;
    default:
        return nullptr;
    }
#else
    runtime = nk_sokol_get_api();
#if defined(NK_SOKOL_BACKEND_GLES3)
#if defined(__EMSCRIPTEN__)
    if (api != NK_GRAPHICS_OPENGL && api != NK_GRAPHICS_OPENGL_ES)
        return nullptr;
#else
    if (api != NK_GRAPHICS_OPENGL_ES)
        return nullptr;
#endif
#else
#if defined(NK_SOKOL_BACKEND_D3D11)
    if (api != NK_GRAPHICS_D3D11)
        return nullptr;
#elif defined(NK_SOKOL_BACKEND_METAL)
    if (api != NK_GRAPHICS_METAL)
        return nullptr;
#else
    if (api != NK_GRAPHICS_OPENGL)
        return nullptr;
#endif
#endif
#endif
    if (!runtime || !runtime->gfx)
        return nullptr;
#if defined(NK_SOKOL_MULTI_CONTEXT)
    if (surface != NK_INVALID_HANDLE) {
        if (primary_runtime_surface == NK_INVALID_HANDLE)
            primary_runtime_surface = surface;
        else if (surface != primary_runtime_surface) {
#if defined(NK_SOKOL_RUNTIME_MATRIX)
            runtime = api == NK_GRAPHICS_OPENGL      ? nk_sokol_glcore_secondary_get_api()
                      : api == NK_GRAPHICS_OPENGL_ES ? nk_sokol_gles3_secondary_get_api()
                                                     : nullptr;
#else
            runtime = nk_sokol_secondary_get_api();
#endif
        }
    }
#endif
    return runtime;
}

static nkgpu_backend convert_backend(const nk_sokol_api *api) {
    if (!api || !api->gfx)
        return 0;
    switch (api->gfx->query_backend()) {
    case SG_BACKEND_GLCORE:
        return NKGPU_BACKEND_GLCORE;
    case SG_BACKEND_GLES3:
        return NKGPU_BACKEND_GLES3;
    case SG_BACKEND_D3D11:
        return NKGPU_BACKEND_D3D11;
    case SG_BACKEND_METAL_IOS:
    case SG_BACKEND_METAL_MACOS:
    case SG_BACKEND_METAL_SIMULATOR:
        return NKGPU_BACKEND_METAL;
    default:
        return 0;
    }
}

static int release_graphics_image(nk_graphics_api graphics_api, const void *runtime,
                                  nk_graphics_device device, uint64_t backend_image) {
    auto *api = static_cast<const nk_sokol_api *>(runtime);
    if (!api || !api->external_image_release || !device.id || !backend_image)
        return 0;
    if (graphics_api == NK_GRAPHICS_OPENGL || graphics_api == NK_GRAPHICS_OPENGL_ES) {
        nk_gpu_headless_context *headless = nullptr;
        for (const auto &slot : renderer_pool.slots) {
            if (slot.active && slot.value.headless && slot.value.device.id == device.id) {
                headless = slot.value.headless;
                break;
            }
        }
        if (headless) {
            char err[256]{};
            if (!nk_gpu_headless_make_current(headless, err, sizeof(err)))
                return 0;
        } else if (!nk_executor_is_current(NK_EXECUTOR_RENDER) &&
                   nk_surface_make_current(device.id) != NK_OK) {
            return 0;
        }
    }
    api->external_image_release(static_cast<uint32_t>(backend_image));
    return 1;
}

static nkgpu_result fail(nkgpu_result code, const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(error_message, sizeof(error_message), format, args);
    va_end(args);
    return code;
}

/* Like fail(), for a Sokol resource that just failed to create (its
 * sg_query_*_state() came back invalid). Sokol's own logger -- installed in
 * nk_sokol_runtime_acquire() -- captures the pool-exhaustion (or other)
 * diagnostic it logs synchronously from inside the failing sg_make_*() call,
 * so callers get "buffer creation failed: buffer pool exhausted" instead of
 * a bare "buffer creation failed" that does not say which pool ran out. */
static nkgpu_result fail_creation(nkgpu_result code, const char *what, bool buffer = false) {
    if (buffer && buffer_pool.buffers.indices.empty()) {
        if (selected_api && selected_api->clear_last_log_message)
            selected_api->clear_last_log_message();
        return fail(code, "%s: buffer pool exhausted (used=%zu, capacity=%zu)", what,
                    buffer_pool.buffers.used, kBufferPoolSize);
    }
    const char *detail =
        selected_api && selected_api->last_log_message ? selected_api->last_log_message() : nullptr;
    const nkgpu_result result =
        detail && *detail ? fail(code, "%s: %s", what, detail) : fail(code, "%s", what);
    if (selected_api && selected_api->clear_last_log_message)
        selected_api->clear_last_log_message();
    return result;
}

static nkgpu_shader_language shader_language_for(nk_graphics_api api) {
    switch (api) {
    case NK_GRAPHICS_OPENGL:
    case NK_GRAPHICS_OPENGL_ES:
        return NKGPU_SHADERLANGUAGE_GLSL;
    case NK_GRAPHICS_D3D11:
        return NKGPU_SHADERLANGUAGE_HLSL5;
    case NK_GRAPHICS_METAL:
        return NKGPU_SHADERLANGUAGE_MSL;
    default:
        return 0;
    }
}

static bool shader_language_matches_renderer(nkgpu_renderer renderer,
                                             nkgpu_shader_language language) {
    const auto *slot = renderer_pool.get(renderer);
    return slot && shader_language_for(slot->value.graphics_api) == language;
}
static sg_vertex_format convert_format(nkgpu_vertex_format f) {
    switch (f) {
    case NKGPU_VERTEXFORMAT_FLOAT:
        return SG_VERTEXFORMAT_FLOAT;
    case NKGPU_VERTEXFORMAT_FLOAT2:
        return SG_VERTEXFORMAT_FLOAT2;
    case NKGPU_VERTEXFORMAT_FLOAT3:
        return SG_VERTEXFORMAT_FLOAT3;
    case NKGPU_VERTEXFORMAT_FLOAT4:
        return SG_VERTEXFORMAT_FLOAT4;
    case NKGPU_VERTEXFORMAT_UBYTE4N:
        return SG_VERTEXFORMAT_UBYTE4N;
    case NKGPU_VERTEXFORMAT_INT:
        return SG_VERTEXFORMAT_INT;
    case NKGPU_VERTEXFORMAT_INT2:
        return SG_VERTEXFORMAT_INT2;
    case NKGPU_VERTEXFORMAT_INT3:
        return SG_VERTEXFORMAT_INT3;
    case NKGPU_VERTEXFORMAT_INT4:
        return SG_VERTEXFORMAT_INT4;
    case NKGPU_VERTEXFORMAT_UINT:
        return SG_VERTEXFORMAT_UINT;
    case NKGPU_VERTEXFORMAT_UINT2:
        return SG_VERTEXFORMAT_UINT2;
    case NKGPU_VERTEXFORMAT_UINT3:
        return SG_VERTEXFORMAT_UINT3;
    case NKGPU_VERTEXFORMAT_UINT4:
        return SG_VERTEXFORMAT_UINT4;
    case NKGPU_VERTEXFORMAT_BYTE4:
        return SG_VERTEXFORMAT_BYTE4;
    case NKGPU_VERTEXFORMAT_BYTE4N:
        return SG_VERTEXFORMAT_BYTE4N;
    case NKGPU_VERTEXFORMAT_UBYTE4:
        return SG_VERTEXFORMAT_UBYTE4;
    case NKGPU_VERTEXFORMAT_SHORT2:
        return SG_VERTEXFORMAT_SHORT2;
    case NKGPU_VERTEXFORMAT_SHORT2N:
        return SG_VERTEXFORMAT_SHORT2N;
    case NKGPU_VERTEXFORMAT_USHORT2:
        return SG_VERTEXFORMAT_USHORT2;
    case NKGPU_VERTEXFORMAT_USHORT2N:
        return SG_VERTEXFORMAT_USHORT2N;
    case NKGPU_VERTEXFORMAT_SHORT4:
        return SG_VERTEXFORMAT_SHORT4;
    case NKGPU_VERTEXFORMAT_SHORT4N:
        return SG_VERTEXFORMAT_SHORT4N;
    case NKGPU_VERTEXFORMAT_USHORT4:
        return SG_VERTEXFORMAT_USHORT4;
    case NKGPU_VERTEXFORMAT_USHORT4N:
        return SG_VERTEXFORMAT_USHORT4N;
    case NKGPU_VERTEXFORMAT_HALF2:
        return SG_VERTEXFORMAT_HALF2;
    case NKGPU_VERTEXFORMAT_HALF4:
        return SG_VERTEXFORMAT_HALF4;
    default:
        return SG_VERTEXFORMAT_INVALID;
    }
}

static sg_pixel_format convert_image_format(nkgpu_image_format format) {
    switch (format) {
    case NKGPU_IMAGEFORMAT_R8:
        return SG_PIXELFORMAT_R8;
    case NKGPU_IMAGEFORMAT_RG8:
        return SG_PIXELFORMAT_RG8;
    case NKGPU_IMAGEFORMAT_RGBA8:
        return SG_PIXELFORMAT_RGBA8;
    case NKGPU_IMAGEFORMAT_BGRA8:
        return SG_PIXELFORMAT_BGRA8;
    case NKGPU_IMAGEFORMAT_R16F:
        return SG_PIXELFORMAT_R16F;
    case NKGPU_IMAGEFORMAT_RG16F:
        return SG_PIXELFORMAT_RG16F;
    case NKGPU_IMAGEFORMAT_RGBA16F:
        return SG_PIXELFORMAT_RGBA16F;
    case NKGPU_IMAGEFORMAT_R32F:
        return SG_PIXELFORMAT_R32F;
    case NKGPU_IMAGEFORMAT_RGBA32F:
        return SG_PIXELFORMAT_RGBA32F;
    case NKGPU_IMAGEFORMAT_R32_UINT:
        return SG_PIXELFORMAT_R32UI;
    case NKGPU_IMAGEFORMAT_DEPTH16:
    case NKGPU_IMAGEFORMAT_DEPTH32F:
        return SG_PIXELFORMAT_DEPTH;
    case NKGPU_IMAGEFORMAT_DEPTH24_STENCIL8:
        return SG_PIXELFORMAT_DEPTH_STENCIL;
    default:
        return SG_PIXELFORMAT_NONE;
    }
}

static bool convert_image_type(nkgpu_image_type type, sg_image_type &out) {
    switch (type) {
    case 0:
    case NKGPU_IMAGETYPE_2D:
        out = SG_IMAGETYPE_2D;
        return true;
    case NKGPU_IMAGETYPE_ARRAY:
    case NKGPU_IMAGETYPE_CUBE_ARRAY:
        out = SG_IMAGETYPE_ARRAY;
        return true;
    case NKGPU_IMAGETYPE_CUBE:
        out = SG_IMAGETYPE_CUBE;
        return true;
    default:
        return false;
    }
}

static bool convert_shader_stage(nkgpu_shader_stage stage, sg_shader_stage &out) {
    switch (stage) {
    case NKGPU_SHADERSTAGE_VERTEX:
        out = SG_SHADERSTAGE_VERTEX;
        return true;
    case NKGPU_SHADERSTAGE_FRAGMENT:
        out = SG_SHADERSTAGE_FRAGMENT;
        return true;
    case NKGPU_SHADERSTAGE_COMPUTE:
        out = SG_SHADERSTAGE_COMPUTE;
        return true;
    default:
        return false;
    }
}

static uint32_t image_format_bytes(nkgpu_image_format format) {
    switch (format) {
    case NKGPU_IMAGEFORMAT_R8:
        return 1;
    case NKGPU_IMAGEFORMAT_RG8:
        return 2;
    case NKGPU_IMAGEFORMAT_RGBA8:
    case NKGPU_IMAGEFORMAT_BGRA8:
    case NKGPU_IMAGEFORMAT_R32F:
    case NKGPU_IMAGEFORMAT_R32_UINT:
        return 4;
    case NKGPU_IMAGEFORMAT_R16F:
        return 2;
    case NKGPU_IMAGEFORMAT_RG16F:
        return 4;
    case NKGPU_IMAGEFORMAT_RGBA16F:
        return 8;
    case NKGPU_IMAGEFORMAT_RGBA32F:
        return 16;
    case NKGPU_IMAGEFORMAT_DEPTH16:
        return 2;
    case NKGPU_IMAGEFORMAT_DEPTH24_STENCIL8:
    case NKGPU_IMAGEFORMAT_DEPTH32F:
        return 4;
    default:
        return 0;
    }
}

static bool image_format_is_depth(nkgpu_image_format format) {
    return format == NKGPU_IMAGEFORMAT_DEPTH16 || format == NKGPU_IMAGEFORMAT_DEPTH24_STENCIL8 ||
           format == NKGPU_IMAGEFORMAT_DEPTH32F;
}

static nkgpu_image_format_support make_image_format_support(nkgpu_image_format format,
                                                            sg_pixelformat_info native,
                                                            sg_features features,
                                                            sg_limits limits) {
    nkgpu_image_format_support support{};
    support.struct_size = sizeof(support);
    support.sampled = native.sample ? 1u : 0u;
    support.filter = native.filter ? 1u : 0u;
    support.render_target = native.render && !image_format_is_depth(format) ? 1u : 0u;
    support.blend = native.blend && !image_format_is_depth(format) ? 1u : 0u;
    support.depth_stencil = native.depth && image_format_is_depth(format) ? 1u : 0u;
    support.multisample = native.msaa && (support.render_target || support.depth_stencil) ? 1u : 0u;
    support.storage = features.compute && limits.max_storage_image_bindings_per_stage > 0 &&
                              (native.read || native.write)
                          ? 1u
                          : 0u;
    support.copy = (support.sampled || support.render_target || support.depth_stencil) ? 1u : 0u;
    support.readback = support.copy ? 1u : 0u;
    return support;
}

static nkgpu_result validate_pipeline_capabilities(const sg_pipeline_desc &desc) {
    if (!selected_api || !selected_api->query_pixelformat)
        return fail(NKGPU_ERROR_UNSUPPORTED, "pipeline format capabilities are unavailable");
    if (desc.compute)
        return NKGPU_OK;
    if (desc.color_count <= 0 || desc.color_count > NKGPU_MAX_COLOR_ATTACHMENTS)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "render pipeline has no color targets");
    const uint32_t max_samples =
        selected_api->query_max_samples
            ? static_cast<uint32_t>(std::max(1, selected_api->query_max_samples()))
            : 1u;
    if (desc.sample_count <= 0 || static_cast<uint32_t>(desc.sample_count) > max_samples)
        return fail(NKGPU_ERROR_UNSUPPORTED, "pipeline sample count is unavailable");
    for (int index = 0; index < desc.color_count; ++index) {
        const sg_pixel_format format = desc.colors[index].pixel_format;
        if (format == SG_PIXELFORMAT_NONE)
            return fail(NKGPU_ERROR_INVALID_ARGUMENT, "render pipeline color format is missing");
        const sg_pixelformat_info support = selected_api->query_pixelformat(format);
        if (!support.render)
            return fail(NKGPU_ERROR_UNSUPPORTED, "pipeline color format is not renderable");
        if (desc.colors[index].blend.enabled && !support.blend)
            return fail(NKGPU_ERROR_UNSUPPORTED, "pipeline color format does not support blending");
        if (desc.sample_count > 1 && !support.msaa)
            return fail(NKGPU_ERROR_UNSUPPORTED, "pipeline color format does not support MSAA");
    }
    if (desc.depth.pixel_format != SG_PIXELFORMAT_NONE) {
        const sg_pixelformat_info support =
            selected_api->query_pixelformat(desc.depth.pixel_format);
        if (!support.depth)
            return fail(NKGPU_ERROR_UNSUPPORTED, "pipeline depth format is unavailable");
        if (desc.sample_count > 1 && !support.msaa)
            return fail(NKGPU_ERROR_UNSUPPORTED, "pipeline depth format does not support MSAA");
    }
    return NKGPU_OK;
}

static void reset_pass_attachment_state(Renderer &renderer) {
    renderer.pass_color_count = 0;
    renderer.pass_color_formats.fill(SG_PIXELFORMAT_NONE);
    renderer.pass_depth_format = SG_PIXELFORMAT_NONE;
    renderer.pass_sample_count = 1;
}

static sg_image_usage convert_image_usage(nkgpu_image_usage usage, bool dynamic_update) {
    sg_image_usage result{};
    result.storage_image = (usage & NKGPU_IMAGE_STORAGE) != 0;
    result.color_attachment = (usage & NKGPU_IMAGE_RENDER_TARGET) != 0;
    result.depth_stencil_attachment = (usage & NKGPU_IMAGE_DEPTH_STENCIL) != 0;
    result.immutable = !dynamic_update;
    result.dynamic_update = dynamic_update;
    return result;
}

static sg_buffer_usage convert_buffer_usage(nkgpu_buffer_usage usage, bool dynamic_update,
                                            bool stream) {
    sg_buffer_usage result{};
    result.vertex_buffer = (usage & NKGPU_BUFFER_VERTEX) != 0;
    result.index_buffer = (usage & NKGPU_BUFFER_INDEX) != 0;
    result.storage_buffer = (usage & NKGPU_BUFFER_STORAGE) != 0;
    /* Sokol needs a bind target even for transfer-only buffers. A vertex
       target is only the allocation/upload target here; NativeKit transfer
       operations bind the underlying object to their copy target explicitly. */
    if (!result.vertex_buffer && !result.index_buffer && !result.storage_buffer)
        result.vertex_buffer = true;
    const bool write_transient =
        (usage & (NKGPU_BUFFER_UNIFORM | NKGPU_BUFFER_TRANSFER)) != 0 && !dynamic_update && !stream;
    result.immutable = !dynamic_update && !stream && !write_transient;
    result.dynamic_update = dynamic_update || stream;
    result.write_transient = write_transient;
    return result;
}

static sg_blend_factor convert_blend_factor(nkgpu_blend_factor value) {
    switch (value) {
    case NKGPU_BLENDFACTOR_ZERO:
        return SG_BLENDFACTOR_ZERO;
    case NKGPU_BLENDFACTOR_ONE:
        return SG_BLENDFACTOR_ONE;
    case NKGPU_BLENDFACTOR_SRC_ALPHA:
        return SG_BLENDFACTOR_SRC_ALPHA;
    case NKGPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA:
        return SG_BLENDFACTOR_ONE_MINUS_SRC_ALPHA;
    case NKGPU_BLENDFACTOR_SRC_COLOR:
        return SG_BLENDFACTOR_SRC_COLOR;
    case NKGPU_BLENDFACTOR_ONE_MINUS_SRC_COLOR:
        return SG_BLENDFACTOR_ONE_MINUS_SRC_COLOR;
    case NKGPU_BLENDFACTOR_DST_COLOR:
        return SG_BLENDFACTOR_DST_COLOR;
    case NKGPU_BLENDFACTOR_ONE_MINUS_DST_COLOR:
        return SG_BLENDFACTOR_ONE_MINUS_DST_COLOR;
    case NKGPU_BLENDFACTOR_DST_ALPHA:
        return SG_BLENDFACTOR_DST_ALPHA;
    case NKGPU_BLENDFACTOR_ONE_MINUS_DST_ALPHA:
        return SG_BLENDFACTOR_ONE_MINUS_DST_ALPHA;
    case NKGPU_BLENDFACTOR_SRC_ALPHA_SATURATED:
        return SG_BLENDFACTOR_SRC_ALPHA_SATURATED;
    case NKGPU_BLENDFACTOR_BLEND_COLOR:
        return SG_BLENDFACTOR_BLEND_COLOR;
    case NKGPU_BLENDFACTOR_ONE_MINUS_BLEND_COLOR:
        return SG_BLENDFACTOR_ONE_MINUS_BLEND_COLOR;
    case NKGPU_BLENDFACTOR_BLEND_ALPHA:
        return SG_BLENDFACTOR_BLEND_ALPHA;
    case NKGPU_BLENDFACTOR_ONE_MINUS_BLEND_ALPHA:
        return SG_BLENDFACTOR_ONE_MINUS_BLEND_ALPHA;
    default:
        return _SG_BLENDFACTOR_DEFAULT;
    }
}

static sg_blend_op convert_blend_op(nkgpu_blend_op value) {
    switch (value) {
    case NKGPU_BLENDOP_ADD:
        return SG_BLENDOP_ADD;
    case NKGPU_BLENDOP_SUBTRACT:
        return SG_BLENDOP_SUBTRACT;
    case NKGPU_BLENDOP_REVERSE_SUBTRACT:
        return SG_BLENDOP_REVERSE_SUBTRACT;
    case NKGPU_BLENDOP_MIN:
        return SG_BLENDOP_MIN;
    case NKGPU_BLENDOP_MAX:
        return SG_BLENDOP_MAX;
    default:
        return _SG_BLENDOP_DEFAULT;
    }
}

static sg_compare_func convert_compare(nkgpu_compare_func value) {
    switch (value) {
    case NKGPU_COMPAREFUNC_ALWAYS:
        return SG_COMPAREFUNC_ALWAYS;
    case NKGPU_COMPAREFUNC_LESS_EQUAL:
        return SG_COMPAREFUNC_LESS_EQUAL;
    case NKGPU_COMPAREFUNC_EQUAL:
        return SG_COMPAREFUNC_EQUAL;
    case NKGPU_COMPAREFUNC_NOT_EQUAL:
        return SG_COMPAREFUNC_NOT_EQUAL;
    case NKGPU_COMPAREFUNC_NEVER:
        return SG_COMPAREFUNC_NEVER;
    case NKGPU_COMPAREFUNC_LESS:
        return SG_COMPAREFUNC_LESS;
    case NKGPU_COMPAREFUNC_GREATER:
        return SG_COMPAREFUNC_GREATER;
    case NKGPU_COMPAREFUNC_GREATER_EQUAL:
        return SG_COMPAREFUNC_GREATER_EQUAL;
    default:
        return _SG_COMPAREFUNC_DEFAULT;
    }
}

static sg_stencil_op convert_stencil_op(nkgpu_stencil_op value) {
    switch (value) {
    case NKGPU_STENCILOP_KEEP:
        return SG_STENCILOP_KEEP;
    case NKGPU_STENCILOP_ZERO:
        return SG_STENCILOP_ZERO;
    case NKGPU_STENCILOP_INVERT:
        return SG_STENCILOP_INVERT;
    case NKGPU_STENCILOP_INCREMENT_WRAP:
        return SG_STENCILOP_INCR_WRAP;
    case NKGPU_STENCILOP_DECREMENT_WRAP:
        return SG_STENCILOP_DECR_WRAP;
    default:
        return _SG_STENCILOP_DEFAULT;
    }
}

static sg_stencil_face_state convert_stencil_face(const nkgpu_stencil_face_state &value) {
    return {convert_compare(value.compare), convert_stencil_op(value.fail_op),
            convert_stencil_op(value.depth_fail_op), convert_stencil_op(value.pass_op)};
}
static sg_uniform_type convert_uniform(nkgpu_uniform_type t) {
    switch (t) {
    case 1:
        return SG_UNIFORMTYPE_FLOAT;
    case 2:
        return SG_UNIFORMTYPE_FLOAT2;
    case 3:
        return SG_UNIFORMTYPE_FLOAT3;
    case 4:
        return SG_UNIFORMTYPE_FLOAT4;
    case 5:
        return SG_UNIFORMTYPE_INT;
    case 6:
        return SG_UNIFORMTYPE_INT2;
    case 7:
        return SG_UNIFORMTYPE_INT3;
    case 8:
        return SG_UNIFORMTYPE_INT4;
    case 9:
        return SG_UNIFORMTYPE_MAT4;
    default:
        return SG_UNIFORMTYPE_INVALID;
    }
}
extern "C" {
const char *nkgpu_last_error(void) {
    return error_message;
}

nk_graphics_api nkgpu_default_graphics_api(void) {
#if defined(NK_SOKOL_BACKEND_GLES3)
    return NK_GRAPHICS_OPENGL_ES;
#elif defined(NK_SOKOL_BACKEND_D3D11)
    return NK_GRAPHICS_D3D11;
#elif defined(NK_SOKOL_BACKEND_METAL)
    return NK_GRAPHICS_METAL;
#else
    return NK_GRAPHICS_OPENGL;
#endif
}

nkgpu_backend nkgpu_query_backend(nkgpu_renderer renderer) {
    auto *slot = renderer_pool.get(renderer);
    return slot ? convert_backend(slot->value.api) : 0;
}

nk_graphics_api nkgpu_query_graphics_api(nkgpu_renderer renderer) {
    auto *slot = renderer_pool.get(renderer);
    return slot ? slot->value.graphics_api : static_cast<nk_graphics_api>(0);
}

nkgpu_result nkgpu_renderer_get_state(nkgpu_renderer renderer, nkgpu_renderer_state *out_state) {
    auto *slot = renderer_pool.get(renderer);
    if (!slot || !out_state)
        return fail(!out_state ? NKGPU_ERROR_INVALID_ARGUMENT : NKGPU_ERROR_INVALID_HANDLE,
                    "invalid renderer state query");
    switch (slot->value.state) {
    case RendererState::Ready:
        *out_state = NKGPU_RENDERER_READY;
        break;
    case RendererState::FrameActive:
        *out_state = NKGPU_RENDERER_FRAME_ACTIVE;
        break;
    case RendererState::Lost:
        *out_state = NKGPU_RENDERER_LOST;
        break;
    }
    return NKGPU_OK;
}

nkgpu_result nkgpu_renderer_get_stats(nkgpu_renderer renderer, nkgpu_renderer_stats *out_stats) {
    auto *slot = renderer_pool.get(renderer);
    if (!slot || !out_stats)
        return fail(!out_stats ? NKGPU_ERROR_INVALID_ARGUMENT : NKGPU_ERROR_INVALID_HANDLE,
                    "invalid renderer statistics query");
    const Renderer &owner = slot->value;
    nkgpu_renderer_stats stats{};
    stats.struct_size = sizeof(stats);
    stats.frames = owner.frames;
    stats.passes = owner.passes;
    stats.draw_calls = owner.draw_calls;
    stats.upload_bytes = owner.upload_bytes;
    stats.resource_creations = owner.resource_creations;
    stats.resource_destructions = owner.resource_destructions;
    stats.surface_recreations = owner.surface_recreations;
    stats.device_losses = owner.device_losses;
    stats.failed_allocations = owner.failed_allocations;
    for (const auto &resource : buffer_pool.slots) {
        if (resource.active && resource.value.owner == renderer) {
            ++stats.buffers_live;
            stats.buffer_bytes += resource.value.size;
        }
    }
    for (const auto &resource : image_pool.slots) {
        if (resource.active && resource.value.owner == renderer) {
            ++stats.images_live;
            const uint64_t bytes = resource.value.pixels.size();
            stats.image_bytes += bytes;
            if (resource.value.usage & (NKGPU_IMAGE_RENDER_TARGET | NKGPU_IMAGE_DEPTH_STENCIL)) {
                ++stats.render_targets_live;
                stats.render_target_bytes += bytes;
            }
        }
    }
    for (const auto &resource : sampler_pool.slots)
        if (resource.active && resource.value.owner == renderer)
            ++stats.samplers_live;
    for (const auto &resource : shader_pool.slots)
        if (resource.active && resource.value.owner == renderer)
            ++stats.shaders_live;
    for (const auto &resource : pipeline_pool.slots)
        if (resource.active && resource.value.owner == renderer)
            ++stats.pipelines_live;
    *out_stats = stats;
    return NKGPU_OK;
}

nkgpu_result nkgpu_query_features(nkgpu_renderer renderer, nkgpu_features *out_features) {
    auto *slot = renderer_pool.get(renderer);
    if (!slot || !out_features)
        return fail(!out_features ? NKGPU_ERROR_INVALID_ARGUMENT : NKGPU_ERROR_INVALID_HANDLE,
                    "invalid GPU feature query");
    if (out_features->struct_size < sizeof(nkgpu_features))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "feature query output is too small");
    if (slot->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    const nkgpu_result activated = activate_renderer(renderer);
    if (activated != NKGPU_OK)
        return activated;
    const sg_features native = selected_api->query_features();
    nkgpu_features features{};
    features.struct_size = sizeof(features);
    const sg_limits native_limits = selected_api->query_limits();
    features.mrt_count = static_cast<uint32_t>(std::min(
        native_limits.max_color_attachments, static_cast<int>(NKGPU_MAX_COLOR_ATTACHMENTS)));
    features.max_samples =
        selected_api->query_max_samples
            ? static_cast<uint32_t>(std::max(1, selected_api->query_max_samples()))
            : 1u;
    features.storage_buffer =
        native.compute && native_limits.max_storage_buffer_bindings_per_stage > 0 ? 1u : 0u;
    features.storage_image =
        native.compute && native_limits.max_storage_image_bindings_per_stage > 0 ? 1u : 0u;
    features.compute = native.compute ? 1u : 0u;
    features.instancing = 1;
    features.buffer_copy =
        slot->value.api->transfer && slot->value.api->transfer->buffer_copy ? 1u : 0u;
    features.image_copy =
        slot->value.api->transfer && slot->value.api->transfer->image_copy ? 1u : 0u;
    features.image_readback =
        slot->value.api->transfer && slot->value.api->transfer->readback_begin ? 1u : 0u;
    features.buffer_readback =
        slot->value.api->transfer && slot->value.api->transfer->readback_begin_buffer ? 1u : 0u;
    features.buffer_to_image =
        slot->value.api->transfer && slot->value.api->transfer->buffer_to_image ? 1u : 0u;
    features.image_to_buffer =
        slot->value.api->transfer && slot->value.api->transfer->image_to_buffer ? 1u : 0u;
    features.timestamps = slot->value.api->transfer &&
                                  slot->value.api->transfer->timestamp_supported &&
                                  slot->value.api->transfer->timestamp_supported() &&
                                  slot->value.api->transfer->timestamp_begin &&
                                  slot->value.api->transfer->timestamp_end &&
                                  slot->value.api->transfer->timestamp_status &&
                                  slot->value.api->transfer->timestamp_elapsed_ns
                              ? 1u
                              : 0u;
    *out_features = features;
    return NKGPU_OK;
}

nkgpu_result nkgpu_query_limits(nkgpu_renderer renderer, nkgpu_limits *out_limits) {
    auto *slot = renderer_pool.get(renderer);
    if (!slot || !out_limits)
        return fail(!out_limits ? NKGPU_ERROR_INVALID_ARGUMENT : NKGPU_ERROR_INVALID_HANDLE,
                    "invalid GPU limit query");
    if (out_limits->struct_size < sizeof(nkgpu_limits))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "limit query output is too small");
    if (slot->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    const nkgpu_result activated = activate_renderer(renderer);
    if (activated != NKGPU_OK)
        return activated;
    const sg_limits native = selected_api->query_limits();
    nkgpu_limits limits{};
    limits.struct_size = sizeof(limits);
    limits.max_texture_size = static_cast<uint32_t>(std::max(0, native.max_image_size_2d));
    limits.max_array_layers = static_cast<uint32_t>(std::max(0, native.max_image_array_layers));
    limits.max_vertex_attributes = static_cast<uint32_t>(std::max(0, native.max_vertex_attrs));
    limits.max_color_attachments = static_cast<uint32_t>(std::min(
        std::max(0, native.max_color_attachments), static_cast<int>(NKGPU_MAX_COLOR_ATTACHMENTS)));
    limits.max_texture_bindings =
        static_cast<uint32_t>(std::max(0, native.max_texture_bindings_per_stage));
    limits.max_storage_buffer_bindings =
        static_cast<uint32_t>(std::max(0, native.max_storage_buffer_bindings_per_stage));
    limits.max_storage_image_bindings =
        static_cast<uint32_t>(std::max(0, native.max_storage_image_bindings_per_stage));
    limits.max_cube_size = static_cast<uint32_t>(std::max(0, native.max_image_size_cube));
    *out_limits = limits;
    return NKGPU_OK;
}

nkgpu_result nkgpu_query_image_format_support(nkgpu_renderer renderer, nkgpu_image_format format,
                                              nkgpu_image_format_support *out_support) {
    auto *slot = renderer_pool.get(renderer);
    if (!slot || !out_support)
        return fail(!out_support ? NKGPU_ERROR_INVALID_ARGUMENT : NKGPU_ERROR_INVALID_HANDLE,
                    "invalid image format support query");
    if (out_support->struct_size < sizeof(nkgpu_image_format_support))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "image format support output is too small");
    const sg_pixel_format native_format = convert_image_format(format);
    if (!image_format_bytes(format) || native_format == SG_PIXELFORMAT_NONE)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid image format");
    if (slot->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    const nkgpu_result activated = activate_renderer(renderer);
    if (activated != NKGPU_OK)
        return activated;
    if (!selected_api->query_pixelformat)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image format capabilities are unavailable");
    const sg_features features = selected_api->query_features();
    const sg_limits limits = selected_api->query_limits();
    *out_support = make_image_format_support(format, selected_api->query_pixelformat(native_format),
                                             features, limits);
#if defined(__EMSCRIPTEN__)
    /* WebGL2 has no portable DEPTH_COMPONENT readPixels format. The GL
       runtime converts floating depth through an internal RGBA8 pass, while
       depth-stencil readback remains unavailable because stencil is not
       sampleable through that path. */
    if (image_format_is_depth(format))
        out_support->readback = native_format == SG_PIXELFORMAT_DEPTH ? 1u : 0u;
#endif
    return NKGPU_OK;
}

nkgpu_result nkgpu_get_native_context(nkgpu_renderer renderer, nkgpu_native_context *out_context) {
    auto *slot = renderer_pool.get(renderer);
    if (!slot || !out_context)
        return fail(!out_context ? NKGPU_ERROR_INVALID_ARGUMENT : NKGPU_ERROR_INVALID_HANDLE,
                    "invalid native context query");
    if (out_context->struct_size < sizeof(nkgpu_native_context))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "native context output is too small");
    if (slot->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    const nkgpu_result activated = activate_renderer(renderer);
    if (activated != NKGPU_OK)
        return activated;
    nkgpu_native_context context{};
    context.struct_size = sizeof(context);
    context.backend = convert_backend(slot->value.api);
    context.device = slot->value.native_device;
    context.context =
        slot->value.has_context_target ? slot->value.context_target.native_context : 0;
    *out_context = context;
    return NKGPU_OK;
}

#if defined(NKGPU_TESTING)
void nkgpu_test_fail_next_image_creation(void) {
    fail_next_image_creation = true;
}
void nkgpu_test_fail_next_buffer_creation(void) {
    fail_next_buffer_creation = true;
}
void nkgpu_test_fail_next_present(void) {
    fail_next_present = true;
}

int32_t nkgpu_test_generation_exhaustion(void) {
    Pool<uint32_t, BufferKind, 2> rotating;
    const auto first = rotating.add(1);
    auto *slot = rotating.get(first);
    if (!slot)
        return 0;
    slot->pins = 1;
    rotating.remove(*slot);
    const auto second = rotating.add(2);
    if (!second || rotating.add(3) || rotating.buffers.peak != 2 || rotating.buffers.used != 2)
        return 0;
    rotating.release(*slot);
    if (rotating.buffers.used != 1 || !rotating.add(3) || rotating.get(first))
        return 0;

    using TestPool = Pool<uint32_t, BufferKind, 1>;

    TestPool immediate;
    const auto stale = immediate.add(1);
    auto *stale_slot = immediate.get(stale);
    if (!stale || !stale_slot)
        return 0;
    immediate.remove(*stale_slot);
    for (uint32_t cycle = 0; cycle != 4094; ++cycle) {
        const auto current = immediate.add(cycle);
        auto *current_slot = immediate.get(current);
        if (!current || current == stale || !current_slot)
            return 0;
        immediate.remove(*current_slot);
    }
    if (immediate.get(stale) || immediate.add(2) != 0)
        return 0;

    TestPool pinned;
    const auto retained = pinned.add(1);
    auto *retained_slot = pinned.get(retained);
    if (!retained || !retained_slot)
        return 0;
    retained_slot->pins = 1;
    pinned.remove(*retained_slot);
    if (!pinned.get_retained(retained))
        return 0;
    pinned.release(*retained_slot);
    if (pinned.get_retained(retained))
        return 0;
    for (uint32_t cycle = 0; cycle != 4094; ++cycle) {
        const auto current = pinned.add(cycle);
        auto *current_slot = pinned.get(current);
        if (!current || !current_slot)
            return 0;
        pinned.remove(*current_slot);
    }
    if (pinned.add(2) != 0)
        return 0;

    using ExpandablePool = Pool<uint32_t, UniformBuilderKind, 16, true>;
    ExpandablePool transient;
    for (uint32_t cycle = 0; cycle != 65520; ++cycle) {
        const auto current = transient.add(cycle);
        auto *current_slot = transient.get(current);
        if (!current || !current_slot)
            return 0;
        transient.remove(*current_slot);
    }
    return transient.add(65520) != 0 ? 1 : 0;
}

void nkgpu_test_forbid_surface_target_queries(void) {
    forbid_surface_target_queries.store(true, std::memory_order_release);
}

void nkgpu_test_allow_surface_target_queries(void) {
    forbid_surface_target_queries.store(false, std::memory_order_release);
}

nkgpu_result nkgpu_test_lose_after_frames(nkgpu_renderer renderer, uint32_t frames) {
    auto *slot = renderer_pool.get(renderer);
    if (!slot)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (slot->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    slot->value.test_frames_before_loss = frames;
    return NKGPU_OK;
}

void nkgpu_test_lose_all_after_frames(uint32_t frames) {
    for (auto &slot : renderer_pool.slots)
        if (slot.active && slot.value.state != RendererState::Lost)
            slot.value.test_frames_before_loss = frames;
}

void nkgpu_test_invalidate_all(void) {
    for (uint32_t index = 0; index < renderer_pool.slots.size(); ++index) {
        auto &slot = renderer_pool.slots[index];
        if (slot.active) {
            const Handle handle =
                (uint32_t(RendererKind) << 28) | (uint32_t(slot.generation) << 16) | (index + 1);
            mark_renderer_lost(handle, slot.value);
        }
    }
}

nkgpu_result nkgpu_test_invalidate_surface(nkgpu_renderer renderer) {
    auto *slot = renderer_pool.get(renderer);
    if (!slot)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    mark_renderer_lost(renderer, slot->value);
    return NKGPU_OK;
}
#endif

nkgpu_result nkgpu_surface_create(nk_window window, int32_t width, int32_t height,
                                  nk_surface *out) {
    return nkgpu_surface_create_for_api(window, nkgpu_default_graphics_api(), width, height, out);
}

nkgpu_result nkgpu_surface_create_for_api(nk_window window, nk_graphics_api api, int32_t width,
                                          int32_t height, nk_surface *out) {
    if (!window || width <= 0 || height <= 0 || !out)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid surface arguments");
    if (api != NK_GRAPHICS_OPENGL && api != NK_GRAPHICS_OPENGL_ES && api != NK_GRAPHICS_D3D11 &&
        api != NK_GRAPHICS_METAL)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "unsupported graphics API request");
    if (!api_for_graphics_api(api))
        return fail(NKGPU_ERROR_UNKNOWN, "requested Sokol runtime backend is unavailable");
    nk_surface_options o{};
    o.struct_size = sizeof(o);
    o.flags = api == NK_GRAPHICS_OPENGL ? NK_SURFACE_FORWARD_COMPATIBLE : 0;
    if (api == NK_GRAPHICS_D3D11 || api == NK_GRAPHICS_METAL)
        o.flags |= NK_SURFACE_DEPTH | NK_SURFACE_STENCIL;
    o.api = api;
    o.major_version = (api == NK_GRAPHICS_OPENGL || api == NK_GRAPHICS_OPENGL_ES) ? 3 : 0;
    o.minor_version = api == NK_GRAPHICS_OPENGL ? 3 : 0;
    o.width = width;
    o.height = height;
    return nk_surface_create(window, &o, out) == NK_OK
               ? NKGPU_OK
               : fail(NKGPU_ERROR_UNKNOWN, "surface: %s", nk_last_error());
}
nkgpu_result nkgpu_surface_resize(nk_surface s, int32_t w, int32_t h) {
    return nk_surface_set_bounds(s, 0, 0, w, h) == NK_OK
               ? NKGPU_OK
               : fail(NKGPU_ERROR_UNKNOWN, "resize: %s", nk_last_error());
}
nkgpu_result nkgpu_surface_destroy(nk_surface s) {
    return nk_surface_destroy(s) == NK_OK
               ? NKGPU_OK
               : fail(NKGPU_ERROR_UNKNOWN, "destroy surface: %s", nk_last_error());
}
static nkgpu_result create_renderer_from_target(nk_surface surface,
                                                const nk_surface_frame_target &target,
                                                nkgpu_renderer *out) {
    if (!surface || !out)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid renderer arguments");
    if (active_renderer)
        return fail(NKGPU_ERROR_WRONG_STATE, "cannot create a renderer during an active frame");
    /* Explicit APIs expose their device/context before a drawable is
       prepared. Renderer creation only needs that device identity; the
       dimensions and native presentation target are validated when the first
       frame is acquired. */
    if (target.struct_size < sizeof(nk_surface_frame_target) || target.api == 0)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid frame target");
    if (!target.device.id)
        return fail(NKGPU_ERROR_UNKNOWN, "surface has no graphics-device identity");
    if ((target.api == NK_GRAPHICS_D3D11 && (!target.native_device || !target.native_context)) ||
        (target.api == NK_GRAPHICS_METAL && (!target.native_device || !target.native_context)))
        return fail(NKGPU_ERROR_UNKNOWN, "explicit surface target is missing native tokens");
    const nk_sokol_api *api = api_for_graphics_api(target.api, surface);
    if (!api || !api->runtime_acquire || !api->runtime_release || !api->gfx)
        return fail(NKGPU_ERROR_UNKNOWN, "surface graphics backend is unavailable");
    sg_desc desc{};
    const bool explicit_backend =
        target.api == NK_GRAPHICS_D3D11 || target.api == NK_GRAPHICS_METAL;
    const sg_pixel_format color_format =
        explicit_backend ? SG_PIXELFORMAT_BGRA8 : SG_PIXELFORMAT_RGBA8;
    const sg_pixel_format depth_format = explicit_backend && !target.native_depth_stencil_target
                                             ? SG_PIXELFORMAT_NONE
                                             : SG_PIXELFORMAT_DEPTH_STENCIL;
    desc.environment.defaults = {
        .color_format = color_format, .depth_format = depth_format, .sample_count = 1};
    // Every mesh needs its own vertex, index, and edge buffers, so Sokol's
    // default of 128 buffers for the whole process runs out after a few dozen
    // objects and rendering fails with "buffer creation failed". The image,
    // sampler, view, shader and pipeline pools have the same problem: their
    // Sokol defaults (128/64/256/32/64) are smaller than the matching
    // NativeKit handle tables, so Sokol's pool -- not NativeKit's -- was the
    // real, lower, silent cap. Keep every pair in agreement at the sizes
    // declared above.
    desc.buffer_pool_size = static_cast<int>(kBufferPoolSize);
    desc.image_pool_size = static_cast<int>(kImagePoolSize);
    desc.sampler_pool_size = static_cast<int>(kSamplerPoolSize);
    desc.view_pool_size = static_cast<int>(kViewPoolSize);
    desc.shader_pool_size = static_cast<int>(kShaderPoolSize);
    desc.pipeline_pool_size = static_cast<int>(kPipelinePoolSize);
    if (target.api == NK_GRAPHICS_D3D11) {
        desc.environment.d3d11.device =
            reinterpret_cast<const void *>(static_cast<uintptr_t>(target.native_device));
        desc.environment.d3d11.device_context =
            reinterpret_cast<const void *>(static_cast<uintptr_t>(target.native_context));
    } else if (target.api == NK_GRAPHICS_METAL) {
        desc.environment.metal.device =
            reinterpret_cast<const void *>(static_cast<uintptr_t>(target.native_device));
    }
    if (nk_graphics_device_retain(target.device) != NK_OK)
        return fail(NKGPU_ERROR_UNKNOWN, "graphics device retention failed");
    if (api->runtime_is_compatible &&
        !api->runtime_is_compatible(&desc, target.device, target.native_device)) {
        nk_graphics_device_release(target.device);
        return fail(NKGPU_ERROR_WRONG_STATE,
                    "surface graphics device is incompatible with the active Sokol runtime");
    }
    if (!api->runtime_acquire(&desc, target.device, target.native_device)) {
        nk_graphics_device_release(target.device);
        return fail(NKGPU_ERROR_UNKNOWN, "Sokol graphics runtime acquisition failed");
    }
    Renderer renderer_state{};
    renderer_state.surface = surface;
    renderer_state.api = api;
    renderer_state.graphics_api = target.api;
    renderer_state.device = target.device;
    renderer_state.native_device = target.native_device;
    renderer_state.native_context = target.native_context;
    renderer_state.context_generation = target.reserved[0];
    renderer_state.context_target = target;
    renderer_state.context_target.frame = NK_INVALID_HANDLE;
    renderer_state.context_target.native_target = 0;
    renderer_state.context_target.native_depth_stencil_target = 0;
    renderer_state.has_context_target = target.native_context != 0;
    renderer_state.surface_color_format = color_format;
    renderer_state.surface_depth_format = depth_format;
    Handle h = renderer_pool.add(renderer_state);
    if (!h) {
        api->runtime_release();
        nk_graphics_device_release(target.device);
        return fail(NKGPU_ERROR_UNKNOWN, "renderer pool full");
    }
#if defined(__EMSCRIPTEN__)
    // Another renderer can change the runtime cache even if it is destroyed before our next frame.
    for (auto &slot : renderer_pool.slots)
        if (slot.active)
            slot.value.exclusive_webgl = false;
#endif
    selected_renderer = h;
    selected_api = api;
    *out = h;
    return NKGPU_OK;
}
nkgpu_result nkgpu_renderer_create(nk_surface surface, nkgpu_renderer *out) {
    if (!surface || !out)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid renderer arguments");
    /* Explicit APIs initialize against the surface-owned device without
       acquiring a presentation image. The first frame prepares its target. */
    nk_surface_frame_target target{};
    target.struct_size = sizeof(target);
    if (nk_surface_get_frame_target(surface, &target) != NK_OK)
        return fail(NKGPU_ERROR_UNKNOWN, "surface target query: %s", nk_last_error());
    const bool context_backend =
        target.api == NK_GRAPHICS_OPENGL || target.api == NK_GRAPHICS_OPENGL_ES;
    if (context_backend && nk_surface_make_current(surface) != NK_OK)
        return fail(NKGPU_ERROR_UNKNOWN, "current: %s", nk_last_error());
    if (context_backend && nk_surface_get_frame_target(surface, &target) != NK_OK)
        return fail(NKGPU_ERROR_UNKNOWN, "surface target query: %s", nk_last_error());
    return create_renderer_from_target(surface, target, out);
}

nkgpu_result nkgpu_renderer_create_for_frame_target(nk_surface surface,
                                                    const nk_surface_frame_target *frame_target,
                                                    nkgpu_renderer *out_renderer) {
    if (!nk_executor_is_current(NK_EXECUTOR_RENDER))
        return fail(NKGPU_ERROR_WRONG_THREAD, "renderer creation requires the render executor");
    if (!frame_target)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "frame target is null");
    const nkgpu_result bound = nkgpu_bind_frame_target(frame_target);
    if (bound != NKGPU_OK)
        return bound;
    return create_renderer_from_target(surface, *frame_target, out_renderer);
}

nkgpu_result nkgpu_renderer_create_headless(nkgpu_renderer *out_renderer) {
    return nkgpu_renderer_create_headless_for_api(nkgpu_default_graphics_api(), out_renderer);
}

nkgpu_result nkgpu_renderer_create_headless_for_api(nk_graphics_api graphics_api,
                                                    nkgpu_renderer *out) {
    if (!out)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid headless renderer arguments");
    if (active_renderer)
        return fail(NKGPU_ERROR_WRONG_STATE, "cannot create a renderer during an active frame");
    if (graphics_api != NK_GRAPHICS_OPENGL && graphics_api != NK_GRAPHICS_OPENGL_ES &&
        graphics_api != NK_GRAPHICS_D3D11 && graphics_api != NK_GRAPHICS_METAL)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "unsupported graphics API request");
    const nk_sokol_api *api = api_for_graphics_api(graphics_api);
    if (!api || !api->runtime_acquire || !api->runtime_release || !api->gfx)
        return fail(NKGPU_ERROR_UNSUPPORTED, "requested Sokol runtime backend is unavailable");

    nk_gpu_headless_context *headless = nullptr;
    uint64_t native_device = 0;
    uint64_t native_context = 0;
    char err[256]{};
    if (!nk_gpu_headless_create(graphics_api, &headless, &native_device, &native_context, err,
                                sizeof(err))) {
        return fail(NKGPU_ERROR_UNSUPPORTED, "headless context: %s", err);
    }

    /* Keep the high bit set within uint32_t so synthetic headless device IDs never collide with
     * real window surface handles. */
    static std::atomic<uint32_t> next_headless_device_id{0x80000001u};
    uint32_t headless_id = next_headless_device_id.fetch_add(1, std::memory_order_relaxed);
    if ((headless_id & 0x7FFFFFFFu) == 0u)
        headless_id |= 1u;
    nk_graphics_device device{};
    device.id = headless_id | 0x80000000u;

    sg_desc desc{};
    const bool explicit_backend =
        graphics_api == NK_GRAPHICS_D3D11 || graphics_api == NK_GRAPHICS_METAL;
    const sg_pixel_format color_format =
        explicit_backend ? SG_PIXELFORMAT_BGRA8 : SG_PIXELFORMAT_RGBA8;
    const sg_pixel_format depth_format = SG_PIXELFORMAT_DEPTH_STENCIL;
    desc.environment.defaults = {
        .color_format = color_format, .depth_format = depth_format, .sample_count = 1};
    desc.buffer_pool_size = static_cast<int>(kBufferPoolSize);
    desc.image_pool_size = static_cast<int>(kImagePoolSize);
    desc.sampler_pool_size = static_cast<int>(kSamplerPoolSize);
    desc.view_pool_size = static_cast<int>(kViewPoolSize);
    desc.shader_pool_size = static_cast<int>(kShaderPoolSize);
    desc.pipeline_pool_size = static_cast<int>(kPipelinePoolSize);
    if (graphics_api == NK_GRAPHICS_D3D11) {
        desc.environment.d3d11.device =
            reinterpret_cast<const void *>(static_cast<uintptr_t>(native_device));
        desc.environment.d3d11.device_context =
            reinterpret_cast<const void *>(static_cast<uintptr_t>(native_context));
    } else if (graphics_api == NK_GRAPHICS_METAL) {
        desc.environment.metal.device =
            reinterpret_cast<const void *>(static_cast<uintptr_t>(native_device));
    }

    if (api->runtime_is_compatible && !api->runtime_is_compatible(&desc, device, native_device)) {
        nk_gpu_headless_destroy(headless);
        return fail(NKGPU_ERROR_WRONG_STATE,
                    "headless graphics device is incompatible with the active Sokol runtime");
    }
    if (!api->runtime_acquire(&desc, device, native_device)) {
        nk_gpu_headless_destroy(headless);
        return fail(NKGPU_ERROR_UNKNOWN, "Sokol graphics runtime acquisition failed");
    }

    Renderer renderer_state{};
    renderer_state.surface = NK_INVALID_HANDLE;
    renderer_state.headless = headless;
    renderer_state.api = api;
    renderer_state.graphics_api = graphics_api;
    renderer_state.device = device;
    renderer_state.native_device = native_device;
    renderer_state.native_context = native_context;
    renderer_state.surface_color_format = color_format;
    renderer_state.surface_depth_format = depth_format;
    Handle h = renderer_pool.add(renderer_state);
    if (!h) {
        api->runtime_release();
        nk_gpu_headless_destroy(headless);
        return fail(NKGPU_ERROR_UNKNOWN, "renderer pool full");
    }
    nk_core_graphics_device_set_inline_release(device, 1);
    selected_renderer = h;
    selected_api = api;
    *out = h;
    return NKGPU_OK;
}
static void destroy_image_backend(Image &image) {
    if (image.storage_image.id)
        sg_destroy_view(image.storage_image);
    if (image.depth_attachment.id)
        sg_destroy_view(image.depth_attachment);
    if (image.resolve_attachment.id)
        sg_destroy_view(image.resolve_attachment);
    if (image.color_attachment.id)
        sg_destroy_view(image.color_attachment);
    if (image.external_image.id) {
        nk_graphics_image_release(image.external_image);
        image.external_image = {};
        image.object = {};
        image.view = {};
    } else if (image.view.id) {
        sg_destroy_view(image.view);
    }
    if (image.object.id)
        sg_destroy_image(image.object);
    image = {};
}

static void destroy_buffer_backend(Buffer &buffer) {
    if (buffer.storage_view.id)
        sg_destroy_view(buffer.storage_view);
    if (buffer.object.id)
        sg_destroy_buffer(buffer.object);
    buffer = {};
}

static sg_load_action convert_load_action(nkgpu_load_action action) {
    switch (action) {
    case NKGPU_LOADACTION_LOAD:
        return SG_LOADACTION_LOAD;
    case NKGPU_LOADACTION_DISCARD:
        return SG_LOADACTION_DONTCARE;
    case NKGPU_LOADACTION_CLEAR:
    default:
        return SG_LOADACTION_CLEAR;
    }
}

static sg_store_action convert_store_action(nkgpu_store_action action) {
    return action == NKGPU_STOREACTION_DISCARD ? SG_STOREACTION_DONTCARE : SG_STOREACTION_STORE;
}

static bool valid_attachment_action(const nkgpu_attachment_action &action) {
    return action.load_action <= NKGPU_LOADACTION_DISCARD &&
           action.store_action <= NKGPU_STOREACTION_DISCARD;
}

static void fill_color_action(sg_color_attachment_action &native,
                              const nkgpu_attachment_action &action) {
    native.load_action = convert_load_action(action.load_action);
    native.store_action = convert_store_action(action.store_action);
    native.clear_value = {action.clear_color.r, action.clear_color.g, action.clear_color.b,
                          action.clear_color.a};
}

nkgpu_result nkgpu_begin_render_pass(nkgpu_renderer renderer, const nkgpu_render_pass_desc *desc) {
    auto *owner = renderer_pool.get(renderer);
    if (!owner || !desc)
        return fail(!desc ? NKGPU_ERROR_INVALID_ARGUMENT : NKGPU_ERROR_INVALID_HANDLE,
                    "invalid render-pass descriptor");
    if (desc->struct_size < sizeof(nkgpu_render_pass_desc) ||
        desc->color_count > NKGPU_MAX_COLOR_ATTACHMENTS)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid render-pass descriptor size");
    if (owner->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    if (owner->value.state != RendererState::FrameActive || owner->value.in_pass ||
        active_renderer != renderer)
        return fail(NKGPU_ERROR_WRONG_STATE, "render pass requires a frame with no active pass");
    const nkgpu_result activated = activate_renderer(renderer);
    if (activated != NKGPU_OK)
        return activated;

    sg_pass pass{};
    int32_t pass_width = 0;
    int32_t pass_height = 0;
    uint32_t pass_sample_count = 1;
    std::array<sg_pixel_format, NKGPU_MAX_COLOR_ATTACHMENTS> pass_color_formats{};
    pass_color_formats.fill(SG_PIXELFORMAT_NONE);
    sg_pixel_format pass_depth_format = SG_PIXELFORMAT_NONE;
    for (uint32_t index = 0; index < desc->color_count; ++index) {
        const nkgpu_color_attachment &attachment = desc->colors[index];
        auto *color = image_pool.get(attachment.image);
        if (!color || color->value.owner != renderer || !color->value.color_attachment.id ||
            !(color->value.usage & NKGPU_IMAGE_RENDER_TARGET) ||
            !valid_attachment_action(attachment.action))
            return fail(NKGPU_ERROR_INVALID_HANDLE, "invalid render-pass color attachment");
        if (!pass_width) {
            pass_width = static_cast<int32_t>(color->value.width);
            pass_height = static_cast<int32_t>(color->value.height);
            pass_sample_count = color->value.sample_count;
        }
        if (color->value.width != static_cast<uint32_t>(pass_width) ||
            color->value.height != static_cast<uint32_t>(pass_height) ||
            color->value.sample_count != pass_sample_count)
            return fail(NKGPU_ERROR_INVALID_ARGUMENT,
                        "render-pass attachments have mismatched extents");
        fill_color_action(pass.action.colors[index], attachment.action);
        pass.attachments.colors[index] = color->value.color_attachment;
        pass_color_formats[index] = convert_image_format(color->value.format);
        if (attachment.resolve_image.id) {
            auto *resolve = image_pool.get(attachment.resolve_image);
            if (!resolve || resolve->value.owner != renderer ||
                !resolve->value.resolve_attachment.id ||
                !(resolve->value.usage & NKGPU_IMAGE_RENDER_TARGET))
                return fail(NKGPU_ERROR_INVALID_HANDLE, "invalid render-pass resolve image");
            if (resolve->value.format != color->value.format ||
                resolve->value.width != color->value.width ||
                resolve->value.height != color->value.height || resolve->value.sample_count != 1 ||
                color->value.sample_count <= 1)
                return fail(NKGPU_ERROR_INVALID_ARGUMENT,
                            "render-pass resolve image is incompatible");
            pass.attachments.resolves[index] = resolve->value.resolve_attachment;
        }
    }
    if (desc->depth_stencil.id) {
        auto *depth = image_pool.get(desc->depth_stencil);
        if (!depth || depth->value.owner != renderer || !depth->value.depth_attachment.id ||
            !(depth->value.usage & NKGPU_IMAGE_DEPTH_STENCIL) ||
            !valid_attachment_action(desc->depth_stencil_action))
            return fail(NKGPU_ERROR_INVALID_HANDLE, "invalid render-pass depth attachment");
        if (!pass_width) {
            pass_width = static_cast<int32_t>(depth->value.width);
            pass_height = static_cast<int32_t>(depth->value.height);
            pass_sample_count = depth->value.sample_count;
        }
        if (depth->value.width != static_cast<uint32_t>(pass_width) ||
            depth->value.height != static_cast<uint32_t>(pass_height) ||
            depth->value.sample_count != pass_sample_count)
            return fail(NKGPU_ERROR_INVALID_ARGUMENT,
                        "render-pass depth extent does not match colors");
        pass.action.depth = {convert_load_action(desc->depth_stencil_action.load_action),
                             convert_store_action(desc->depth_stencil_action.store_action),
                             desc->depth_stencil_action.clear_depth};
        pass.action.stencil = {
            convert_load_action(desc->depth_stencil_action.load_action),
            convert_store_action(desc->depth_stencil_action.store_action),
            static_cast<uint8_t>(std::min(desc->depth_stencil_action.clear_stencil, 255u))};
        pass.attachments.depth_stencil = depth->value.depth_attachment;
        pass_depth_format = convert_image_format(depth->value.format);
    }
    if (!pass_width || !pass_height)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "render pass has no attachments");
    owner->value.pass_color_count = desc->color_count;
    owner->value.pass_color_formats = pass_color_formats;
    owner->value.pass_depth_format = pass_depth_format;
    owner->value.pass_sample_count = pass_sample_count;
    sg_begin_pass(&pass);
    owner->value.in_pass = true;
    owner->value.compute_pass = false;
    owner->value.copy_pass = false;
    ++owner->value.passes;
    owner->value.pass_width = pass_width;
    owner->value.pass_height = pass_height;
    owner->value.bindings = {};
    return NKGPU_OK;
}

/*
 * Releases one retained pin. When the slot was retired by its owner and no
 * other batch holds it, the deferred backend objects are destroyed here.
 */
static void unpin_resource(uint32_t kind, uint32_t slot_index, bool backend_available) {
    if (!slot_index)
        return;
    switch (kind) {
    case SamplerKind: {
        if (slot_index > sampler_pool.slots.size())
            return;
        auto &s = sampler_pool.slots[slot_index - 1];
        if (s.pins)
            --s.pins;
        /* Without a reachable backend the slot stays retired and is
           released when the renderer is torn down. */
        if (!s.pins && s.retired && backend_available) {
            sg_destroy_sampler(s.value.object);
            sampler_pool.release(s);
        }
        break;
    }
    case ImageKind: {
        if (slot_index > image_pool.slots.size())
            return;
        auto &s = image_pool.slots[slot_index - 1];
        if (s.pins)
            --s.pins;
        /* Without a reachable backend the slot stays retired and is
           released when the renderer is torn down. */
        if (!s.pins && s.retired && backend_available) {
            destroy_image_backend(s.value);
            image_pool.release(s);
        }
        break;
    }
    case PipelineKind: {
        if (slot_index > pipeline_pool.slots.size())
            return;
        auto &s = pipeline_pool.slots[slot_index - 1];
        if (s.pins)
            --s.pins;
        /* Without a reachable backend the slot stays retired and is
           released when the renderer is torn down. */
        if (!s.pins && s.retired && backend_available) {
            sg_destroy_pipeline(s.value.object);
            pipeline_pool.release(s);
        }
        break;
    }
    case ShaderKind: {
        if (slot_index > shader_pool.slots.size())
            return;
        auto &s = shader_pool.slots[slot_index - 1];
        if (s.pins)
            --s.pins;
        if (!s.pins && s.retired && backend_available) {
            sg_destroy_shader(s.value.object);
            shader_pool.release(s);
        }
        break;
    }
    case BufferKind: {
        if (slot_index > buffer_pool.slots.size())
            return;
        auto &s = buffer_pool.slots[slot_index - 1];
        if (s.pins)
            --s.pins;
        /* Without a reachable backend the slot stays retired and is
           released when the renderer is torn down. */
        if (!s.pins && s.retired && backend_available) {
            destroy_buffer_backend(s.value);
            buffer_pool.release(s);
        }
        break;
    }
    default:
        break;
    }
}
/* Releases every retained graphics image recorded from `from` onward. */
static void release_batch_images(Batch &batch, size_t from) {
    while (batch.retained_images.size() > from) {
        const uint32_t image = batch.retained_images.back();
        batch.retained_images.pop_back();
        nk_graphics_image_release(nk_graphics_image{image});
    }
}
static void destroy_owned(Handle owner, bool backend_available) {
    /*
     * Retired-but-pinned slots keep their backend objects for batch replay, so
     * they are hidden from the loops below. Releasing the batches first drops
     * every pin; `retired` keeps the slot visible here so nothing leaks.
     */
    for (auto &s : batch_pool.slots)
        if (s.active && s.value.owner == owner) {
            for (const auto &retained : s.value.retained)
                unpin_resource(retained.kind, retained.slot, backend_available);
            release_batch_images(s.value, 0);
            batch_pool.remove(s);
        }
    for (auto &s : readback_pool.slots)
        if (s.active && s.value.owner == owner) {
            if (backend_available && selected_api && selected_api->transfer &&
                selected_api->transfer->readback_destroy)
                selected_api->transfer->readback_destroy(s.value.native);
            readback_pool.remove(s);
        }
    for (auto &s : timestamp_pool.slots)
        if (s.active && s.value.owner == owner) {
            if (backend_available && selected_api && selected_api->transfer &&
                selected_api->transfer->timestamp_destroy)
                selected_api->transfer->timestamp_destroy(s.value.native);
            timestamp_pool.remove(s);
        }
    for (auto &s : sampler_pool.slots)
        if ((s.active || s.retired || s.pins) && s.value.owner == owner) {
            s.pins = 0;
            if (backend_available)
                sg_destroy_sampler(s.value.object);
            record_resource_destroyed(owner);
            sampler_pool.remove(s);
        }
    for (auto &s : image_pool.slots)
        if ((s.active || s.retired || s.pins) && s.value.owner == owner) {
            s.pins = 0;
            if (backend_available)
                destroy_image_backend(s.value);
            record_resource_destroyed(owner);
            image_pool.remove(s);
        }
    for (auto &s : pipeline_pool.slots)
        if ((s.active || s.retired || s.pins) && s.value.owner == owner) {
            s.pins = 0;
            if (backend_available)
                sg_destroy_pipeline(s.value.object);
            record_resource_destroyed(owner);
            pipeline_pool.remove(s);
        }
    for (auto &s : shader_pool.slots)
        if ((s.active || s.retired || s.pins) && s.value.owner == owner) {
            s.pins = 0;
            if (backend_available)
                sg_destroy_shader(s.value.object);
            record_resource_destroyed(owner);
            shader_pool.remove(s);
        }
    for (auto &s : buffer_pool.slots)
        if ((s.active || s.retired || s.pins) && s.value.owner == owner) {
            s.pins = 0;
            if (backend_available)
                destroy_buffer_backend(s.value);
            record_resource_destroyed(owner);
            buffer_pool.remove(s);
        }
    for (auto &s : buffer_builder_pool.slots)
        if (s.active && s.value.owner == owner) {
            free(s.value.data);
            buffer_builder_pool.remove(s);
        }
    for (auto &s : pipeline_builder_pool.slots)
        if (s.active && s.value.owner == owner)
            pipeline_builder_pool.remove(s);
    for (auto &s : shader_builder_pool.slots)
        if (s.active && s.value.owner == owner)
            shader_builder_pool.remove(s);
    for (auto &s : uniform_builder_pool.slots)
        if (s.active && s.value.owner == owner) {
            free(s.value.data);
            uniform_builder_pool.remove(s);
        }
    for (auto &s : image_builder_pool.slots)
        if (s.active && s.value.owner == owner) {
            free(s.value.data);
            image_builder_pool.remove(s);
        }
}
nkgpu_result nkgpu_renderer_destroy(nkgpu_renderer h) {
    std::lock_guard batch_lock(batch_submission_mutex);
    auto *s = renderer_pool.get(h);
    if (!s)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    for (const auto &batch : batch_pool.slots)
        if (batch.active && batch.value.owner == h && batch.value.frame_steps)
            return fail(NKGPU_ERROR_WRONG_STATE, "renderer is retained by a frame step");
    if (renderer_is_active(s->value))
        return fail(NKGPU_ERROR_WRONG_STATE, "renderer has active frame");
    if (active_renderer && active_renderer != h)
        return fail(NKGPU_ERROR_WRONG_STATE, "another renderer has an active frame");
    bool backend_available = false;
    if (s->value.state == RendererState::Lost) {
        backend_available = make_renderer_surface_current(s->value);
        if (backend_available) {
            selected_renderer = h;
            selected_api = s->value.api;
        }
    } else {
        backend_available = activate_renderer(h) == NKGPU_OK;
    }
    const nk_sokol_api *api = s->value.api;
    const nk_graphics_device device = s->value.device;
    nk_gpu_headless_context *headless = s->value.headless;
    release_frame_timing(s->value, backend_available);
    if (std::getenv("NKGPU_TRACE_BUFFERS"))
        std::fprintf(stderr,
                     "NativeKit process buffers before renderer teardown: "
                     "used=%zu peak=%zu capacity=%zu free=%zu\n",
                     buffer_pool.buffers.used, buffer_pool.buffers.peak, kBufferPoolSize,
                     buffer_pool.buffers.indices.size());
    destroy_owned(h, backend_available);
    renderer_pool.remove(*s);
    api->runtime_release();
    if (headless) {
        nk_core_graphics_device_set_inline_release(device, 0);
        nk_gpu_headless_destroy(headless);
    } else {
        nk_graphics_device_release(device);
    }
    if (selected_renderer == h) {
        selected_renderer = 0;
        selected_api = nullptr;
    }
    return NKGPU_OK;
}
static nkgpu_result save_buffer(Handle owner, sg_buffer object, uint32_t size,
                                nkgpu_buffer_usage usage, bool dynamic_update, bool stream,
                                const uint8_t *data, nkgpu_buffer *out) {
    Buffer value{};
    value.owner = owner;
    value.object = object;
    value.size = size;
    value.stream = stream;
    value.usage = usage;
    value.dynamic_update = dynamic_update;
    if (!stream && dynamic_update)
        value.pixels.resize(size);
    if (data && size)
        value.pixels.assign(data, data + size);
    if (usage & NKGPU_BUFFER_STORAGE) {
        sg_view_desc view_desc{};
        view_desc.storage_buffer.buffer = object;
        value.storage_view = sg_make_view(&view_desc);
        if (sg_query_view_state(value.storage_view) != SG_RESOURCESTATE_VALID) {
            if (value.storage_view.id)
                sg_destroy_view(value.storage_view);
            sg_destroy_buffer(object);
            record_allocation_failure(owner);
            return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY, "storage-buffer view creation failed");
        }
    }
    Handle h = buffer_pool.add(std::move(value));
    if (!h) {
        if (value.storage_view.id)
            sg_destroy_view(value.storage_view);
        sg_destroy_buffer(object);
        record_allocation_failure(owner);
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "buffer pool exhausted (used=%zu, capacity=%zu)",
                    buffer_pool.buffers.used, kBufferPoolSize);
    }
    record_resource_created(owner, size);
    *out = h;
    return NKGPU_OK;
}
nkgpu_result nkgpu_buffer_create_stream(nkgpu_renderer r, uint32_t capacity,
                                        nkgpu_buffer_usage usage, nkgpu_buffer *out) {
    const uint32_t known_usage = NKGPU_BUFFER_VERTEX | NKGPU_BUFFER_INDEX | NKGPU_BUFFER_STORAGE |
                                 NKGPU_BUFFER_UNIFORM | NKGPU_BUFFER_TRANSFER;
    if (!capacity || capacity > static_cast<uint32_t>(INT32_MAX) || !out ||
        (usage & ~known_usage) || !(usage & (NKGPU_BUFFER_VERTEX | NKGPU_BUFFER_INDEX)) ||
        ((usage & NKGPU_BUFFER_VERTEX) && (usage & NKGPU_BUFFER_INDEX)))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid stream buffer arguments");
    const nkgpu_result idle = require_streaming_resource_access(r);
    if (idle != NKGPU_OK)
        return idle;
    const nkgpu_result activated = activate_renderer(r);
    if (activated != NKGPU_OK)
        return activated;
    if (usage & NKGPU_BUFFER_STORAGE) {
        const sg_features features = selected_api->query_features();
        const sg_limits limits = selected_api->query_limits();
        if (!features.compute || limits.max_storage_buffer_bindings_per_stage <= 0)
            return fail(NKGPU_ERROR_UNSUPPORTED, "storage buffers are unavailable");
    }
    if (consume_buffer_creation_failure(r))
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "injected buffer allocation failure");
    sg_buffer_desc desc{};
    desc.size = capacity;
    desc.usage = convert_buffer_usage(usage, true, true);
    const sg_buffer object = sg_make_buffer(&desc);
    if (sg_query_buffer_state(object) != SG_RESOURCESTATE_VALID) {
        record_allocation_failure(r);
        return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY, "stream buffer creation failed", true);
    }
    return save_buffer(r, object, capacity, usage, true, true, nullptr, out);
}
nkgpu_result nkgpu_buffer_get_stream_info(nkgpu_renderer r, nkgpu_buffer h,
                                          nkgpu_stream_buffer_info *out) {
    auto *renderer = renderer_pool.get(r);
    auto *buffer = buffer_pool.get(h);
    if (!renderer || !buffer || buffer->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign stream buffer");
    if (!out || !buffer->value.stream)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid stream query arguments");
    const nkgpu_result access = require_streaming_resource_access(r);
    if (access != NKGPU_OK)
        return access;
    const nkgpu_result activated = activate_renderer(r);
    if (activated != NKGPU_OK)
        return activated;
    // Testing a full aligned capacity also detects Sokol's lazy frame rewind.
    const uint32_t aligned_capacity = buffer->value.size & ~uint32_t{3};
    const bool has_appends = aligned_capacity && selected_api->query_buffer_will_overflow(
                                                     buffer->value.object, aligned_capacity);
    const auto info = selected_api->query_buffer_info(buffer->value.object);
    const uint32_t used = has_appends ? static_cast<uint32_t>(info.append_pos) : 0;
    *out = {sizeof(*out), buffer->value.size, used,
            buffer->value.size - std::min(used, buffer->value.size)};
    return NKGPU_OK;
}
nkgpu_result nkgpu_buffer_append(nkgpu_renderer r, nkgpu_buffer h, const uint8_t *data,
                                 uint32_t size, uint32_t *out_offset) {
    auto *renderer = renderer_pool.get(r);
    auto *buffer = buffer_pool.get(h);
    if (!renderer || !buffer || buffer->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign stream buffer");
    /*
     * Appends are valid inside a pass or between frames: a recorded frame
     * fills its stream buffers before the batch opens any pass. Sokol rewinds
     * the append cursor when the frame index changes, so the data stays valid
     * until the next commit either way.
     */
    const nkgpu_result access = require_streaming_resource_access(r);
    if (access != NKGPU_OK)
        return access;
    if (!buffer->value.stream || !data || !size || !out_offset)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid stream append arguments");
    nkgpu_stream_buffer_info info{};
    const nkgpu_result queried = nkgpu_buffer_get_stream_info(r, h, &info);
    if (queried != NKGPU_OK)
        return queried;
    const uint64_t aligned_size = (uint64_t{size} + 3) & ~uint64_t{3};
    if (aligned_size > info.remaining)
        return fail(NKGPU_ERROR_BUFFER_OVERFLOW, "stream buffer capacity exceeded");
    const sg_range range{data, size};
    const int offset = sg_append_buffer(buffer->value.object, &range);
    if (offset < 0 || runtime_gfx()->query_buffer_overflow(buffer->value.object))
        return fail(NKGPU_ERROR_UNKNOWN, "stream buffer capacity exceeded");
    renderer->value.upload_bytes += size;
    *out_offset = static_cast<uint32_t>(offset);
    return NKGPU_OK;
}
nkgpu_result nkgpu_buffer_create(nkgpu_renderer r, const uint8_t *data, uint32_t size,
                                 nkgpu_buffer *out) {
    if (!data || !size || !out)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid buffer arguments");
    nkgpu_buffer_desc desc{};
    desc.struct_size = sizeof(desc);
    desc.size = size;
    desc.usage = NKGPU_BUFFER_VERTEX;
    desc.data = data;
    desc.data_size = size;
    return nkgpu_buffer_create_desc(r, &desc, out);
}

nkgpu_result nkgpu_buffer_create_desc(nkgpu_renderer r, const nkgpu_buffer_desc *input,
                                      nkgpu_buffer *out) {
    if (!input || !out || input->struct_size < sizeof(nkgpu_buffer_desc))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid buffer descriptor");
    const nkgpu_buffer_desc &desc = *input;
    const uint32_t known_usage = NKGPU_BUFFER_VERTEX | NKGPU_BUFFER_INDEX | NKGPU_BUFFER_STORAGE |
                                 NKGPU_BUFFER_UNIFORM | NKGPU_BUFFER_TRANSFER;
    const uint32_t size = desc.size ? desc.size : desc.data_size;
    const bool stream = desc.stream != 0;
    const bool dynamic_update = desc.dynamic_update != 0;
    if (!size || size > static_cast<uint32_t>(INT32_MAX) || (desc.usage & ~known_usage) ||
        !desc.usage || desc.data_size > size || (desc.data_size && !desc.data) ||
        (stream && !(desc.usage & (NKGPU_BUFFER_VERTEX | NKGPU_BUFFER_INDEX))) ||
        (stream && (desc.usage & NKGPU_BUFFER_VERTEX) && (desc.usage & NKGPU_BUFFER_INDEX)) ||
        desc.dynamic_update > 1 || desc.stream > 1)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid buffer descriptor values");
    if ((desc.usage & NKGPU_BUFFER_VERTEX) && (desc.usage & NKGPU_BUFFER_INDEX))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "vertex/index buffer usage must be distinct");
    if (!desc.data_size && !stream && !dynamic_update &&
        !(desc.usage & (NKGPU_BUFFER_STORAGE | NKGPU_BUFFER_UNIFORM | NKGPU_BUFFER_TRANSFER)))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "immutable buffer requires initial data");
    const nkgpu_result idle = require_idle_renderer(r);
    if (idle != NKGPU_OK)
        return idle;
    const nkgpu_result activated = activate_renderer(r);
    if (activated != NKGPU_OK)
        return activated;
    if (desc.usage & NKGPU_BUFFER_STORAGE) {
        const sg_features features = selected_api->query_features();
        const sg_limits limits = selected_api->query_limits();
        if (!features.compute || limits.max_storage_buffer_bindings_per_stage <= 0)
            return fail(NKGPU_ERROR_UNSUPPORTED, "storage buffers are unavailable");
    }
    if (consume_buffer_creation_failure(r))
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "injected buffer allocation failure");
    sg_buffer_desc native_desc{};
    native_desc.size = size;
    native_desc.usage = convert_buffer_usage(desc.usage, dynamic_update, stream);
    if (desc.data_size && !dynamic_update && !stream && !native_desc.usage.write_transient)
        native_desc.data = {desc.data, desc.data_size};
    const sg_buffer object = sg_make_buffer(&native_desc);
    if (sg_query_buffer_state(object) != SG_RESOURCESTATE_VALID) {
        record_allocation_failure(r);
        return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY, "buffer creation failed", true);
    }
    if (desc.data_size && (dynamic_update || native_desc.usage.write_transient)) {
        const sg_range initial_data{desc.data, desc.data_size};
        sg_update_buffer(object, &initial_data);
        if (sg_query_buffer_state(object) != SG_RESOURCESTATE_VALID) {
            sg_destroy_buffer(object);
            record_allocation_failure(r);
            return fail(NKGPU_ERROR_OUT_OF_MEMORY, "buffer initial update failed");
        }
    }
    const nkgpu_result saved = save_buffer(r, object, size, desc.usage, dynamic_update, stream,
                                           desc.data_size == size ? desc.data : nullptr, out);
    if (saved != NKGPU_OK)
        return saved;
    if (dynamic_update && desc.data_size) {
        auto *saved_buffer = buffer_pool.get(*out);
        if (saved_buffer->value.pixels.size() != size)
            saved_buffer->value.pixels.resize(size);
        memcpy(saved_buffer->value.pixels.data(), desc.data, desc.data_size);
        saved_buffer->value.has_update_frame = true;
        saved_buffer->value.last_update_frame = renderer_pool.get(r)->value.frames;
    }
    return NKGPU_OK;
}
nkgpu_result nkgpu_buffer_begin(nkgpu_renderer r, uint32_t size, nkgpu_buffer_builder *out) {
    return nkgpu_buffer_begin_kind(r, size, NKGPU_BUFFER_VERTEX, out);
}
nkgpu_result nkgpu_buffer_begin_kind(nkgpu_renderer r, uint32_t size, nkgpu_buffer_usage usage,
                                     nkgpu_buffer_builder *out) {
    if (!size || !out)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid buffer builder");
    const uint32_t known_usage = NKGPU_BUFFER_VERTEX | NKGPU_BUFFER_INDEX | NKGPU_BUFFER_STORAGE |
                                 NKGPU_BUFFER_UNIFORM | NKGPU_BUFFER_TRANSFER;
    if ((usage & ~known_usage) || !usage ||
        ((usage & NKGPU_BUFFER_VERTEX) && (usage & NKGPU_BUFFER_INDEX)) ||
        !(usage & (NKGPU_BUFFER_VERTEX | NKGPU_BUFFER_INDEX)))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid buffer usage");
    const nkgpu_result idle = require_idle_renderer(r);
    if (idle != NKGPU_OK)
        return idle;
    uint8_t *data = (uint8_t *)calloc(1, size);
    if (!data)
        return fail(NKGPU_ERROR_UNKNOWN, "allocation failed");
    Handle h = buffer_builder_pool.add(BufferBuilder{r, data, size, usage});
    if (!h) {
        free(data);
        return fail(NKGPU_ERROR_UNKNOWN, "builder pool full");
    }
    *out = h;
    return NKGPU_OK;
}
nkgpu_result nkgpu_buffer_write_u16(nkgpu_buffer_builder h, uint32_t offset, uint32_t value) {
    auto *s = buffer_builder_pool.get(h);
    if (!s || value > UINT16_MAX || offset > s->value.size || s->value.size - offset < 2)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale/out-of-range buffer builder");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    uint16_t v = (uint16_t)value;
    memcpy(s->value.data + offset, &v, 2);
    return NKGPU_OK;
}
nkgpu_result nkgpu_buffer_write_f32(nkgpu_buffer_builder h, uint32_t offset, float value) {
    auto *s = buffer_builder_pool.get(h);
    if (!s || offset > s->value.size || s->value.size - offset < sizeof(value))
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale/out-of-range buffer builder");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    memcpy(s->value.data + offset, &value, sizeof(value));
    return NKGPU_OK;
}
nkgpu_result nkgpu_buffer_end(nkgpu_buffer_builder h, nkgpu_buffer *out) {
    auto *s = buffer_builder_pool.get(h);
    if (!s || !out)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale buffer builder");
    auto owner = s->value.owner;
    const nkgpu_result idle = require_idle_renderer(owner);
    if (idle != NKGPU_OK)
        return idle;
    const nkgpu_result activated = activate_renderer(owner);
    if (activated != NKGPU_OK)
        return activated;
    const uint32_t size = s->value.size;
    if (consume_buffer_creation_failure(owner)) {
        free(s->value.data);
        buffer_builder_pool.remove(*s);
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "injected buffer allocation failure");
    }
    sg_buffer_desc desc{};
    desc.data = {s->value.data, s->value.size};
    desc.usage = convert_buffer_usage(s->value.usage, false, false);
    sg_buffer b = sg_make_buffer(&desc);
    nkgpu_result result = NKGPU_OK;
    if (sg_query_buffer_state(b) == SG_RESOURCESTATE_VALID)
        result = save_buffer(owner, b, size, s->value.usage, false, false, s->value.data, out);
    else {
        record_allocation_failure(owner);
        result = fail_creation(NKGPU_ERROR_OUT_OF_MEMORY, "buffer creation failed", true);
    }
    free(s->value.data);
    buffer_builder_pool.remove(*s);
    return result;
}
nkgpu_result nkgpu_buffer_destroy(nkgpu_renderer r, nkgpu_buffer h) {
    auto *s = buffer_pool.get(h);
    if (!renderer_pool.get(r) || !s || s->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale/foreign buffer");
    bool backend_available = false;
    const nkgpu_result ready = prepare_resource_destroy(r, backend_available);
    if (ready != NKGPU_OK)
        return ready;
    /* A batch may still reference this buffer; defer its backend destruction. */
    if (backend_available && !s->pins)
        destroy_buffer_backend(s->value);
    record_resource_destroyed(r);
    buffer_pool.remove(*s);
    return NKGPU_OK;
}
/* Uploads `bytes`, the buffer's complete new contents, through Sokol's whole-buffer update. */
static nkgpu_result upload_whole_buffer(nkgpu_renderer r, const Renderer &owner, Buffer &buffer,
                                        const uint8_t *bytes) {
    const sg_range updated_data{bytes, buffer.size};
    const bool same_frame = buffer.has_update_frame && buffer.last_update_frame == owner.frames;
    if (same_frame) {
        /* Sokol permits one persistent update per resource per frame. If the
           caller submits another update before the frame advances, replace the
           idle object so the public arbitrary-range API remains unrestricted. */
        sg_buffer_desc desc{};
        desc.size = buffer.size;
        desc.usage = convert_buffer_usage(buffer.usage, true, false);
        if (consume_buffer_creation_failure(r))
            return fail(NKGPU_ERROR_OUT_OF_MEMORY, "injected buffer allocation failure");
        const sg_buffer object = sg_make_buffer(&desc);
        if (sg_query_buffer_state(object) != SG_RESOURCESTATE_VALID) {
            record_allocation_failure(r);
            return fail(NKGPU_ERROR_OUT_OF_MEMORY, "buffer update allocation failed");
        }
        sg_update_buffer(object, &updated_data);
        if (sg_query_buffer_state(object) != SG_RESOURCESTATE_VALID) {
            sg_destroy_buffer(object);
            record_allocation_failure(r);
            return fail(NKGPU_ERROR_OUT_OF_MEMORY, "buffer update upload failed");
        }
        sg_view storage_view{};
        if (buffer.usage & NKGPU_BUFFER_STORAGE) {
            sg_view_desc view_desc{};
            view_desc.storage_buffer.buffer = object;
            storage_view = sg_make_view(&view_desc);
            if (sg_query_view_state(storage_view) != SG_RESOURCESTATE_VALID) {
                if (storage_view.id)
                    sg_destroy_view(storage_view);
                sg_destroy_buffer(object);
                record_allocation_failure(r);
                return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY,
                                     "updated storage-buffer view failed");
            }
        }
        if (buffer.storage_view.id)
            sg_destroy_view(buffer.storage_view);
        sg_destroy_buffer(buffer.object);
        buffer.object = object;
        buffer.storage_view = storage_view;
    } else {
        /* Sokol rotates dynamic-update backing slots between committed frames. */
        sg_update_buffer(buffer.object, &updated_data);
        if (sg_query_buffer_state(buffer.object) != SG_RESOURCESTATE_VALID) {
            record_allocation_failure(r);
            return fail(NKGPU_ERROR_OUT_OF_MEMORY, "buffer update upload failed");
        }
    }
    buffer.has_update_frame = true;
    buffer.last_update_frame = owner.frames;
    return NKGPU_OK;
}
nkgpu_result nkgpu_buffer_update(nkgpu_renderer r, nkgpu_buffer h, uint32_t offset,
                                 const uint8_t *data, uint32_t size) {
    auto *s = buffer_pool.get(h);
    if (!renderer_pool.get(r) || !s || s->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale/foreign buffer");
    if (!s->value.dynamic_update || s->value.stream || !data || !size || offset > s->value.size ||
        size > s->value.size - offset || s->value.pixels.size() != s->value.size)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "buffer is not updateable or range is invalid");
    if (s->pins)
        return fail(NKGPU_ERROR_WRONG_STATE, "buffer is retained by a sealed batch");
    const nkgpu_result idle = require_idle_renderer(r);
    if (idle != NKGPU_OK)
        return idle;
    const nkgpu_result activated = activate_renderer(r);
    if (activated != NKGPU_OK)
        return activated;
    auto *owner = renderer_pool.get(r);
    uint8_t *const shadow = s->value.pixels.data();
    const sg_range range{data, size};
    if (selected_api->update_buffer_range(s->value.object, offset, &range)) {
        /* The backend wrote only the range in place; the shadow keeps the whole contents for later
           whole-buffer updates and recreation. */
        memmove(shadow + offset, data, size);
        owner->value.upload_bytes += size;
        return NKGPU_OK;
    }
    /* The backend takes only whole-buffer updates. A partial one patches the shadow in place and
       uploads it; a failed upload puts the replaced bytes back, so the shadow still holds what the
       buffer last held. */
    const bool replaces_all = offset == 0 && size == s->value.size;
    std::vector<uint8_t> replaced;
    if (!replaces_all) {
        replaced.assign(shadow + offset, shadow + offset + size);
        memmove(shadow + offset, data, size);
    }
    const nkgpu_result uploaded =
        upload_whole_buffer(r, owner->value, s->value, replaces_all ? data : shadow);
    if (uploaded != NKGPU_OK) {
        if (!replaces_all)
            memcpy(shadow + offset, replaced.data(), size);
        return uploaded;
    }
    if (replaces_all)
        memmove(shadow, data, size);
    owner->value.upload_bytes += s->value.size;
    return NKGPU_OK;
}
nkgpu_result nkgpu_shader_create(nkgpu_renderer r, nkgpu_shader_language language, const char *vs,
                                 const char *fs, nkgpu_shader *out) {
    if (!renderer_pool.get(r))
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (!vs || !fs || !out || !shader_language_matches_renderer(r, language))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid shader arguments");
    const nkgpu_result idle = require_idle_renderer(r);
    if (idle != NKGPU_OK)
        return idle;
    const nkgpu_result activated = activate_renderer(r);
    if (activated != NKGPU_OK)
        return activated;
    sg_shader_desc desc{};
    desc.vertex_func.source = vs;
    desc.fragment_func.source = fs;
    if (language == NKGPU_SHADERLANGUAGE_HLSL5) {
        desc.vertex_func.d3d11_target = "vs_5_0";
        desc.fragment_func.d3d11_target = "ps_5_0";
    }
    if (language == NKGPU_SHADERLANGUAGE_HLSL5) {
        desc.vertex_func.entry = "main";
        desc.fragment_func.entry = "main";
    } else if (language == NKGPU_SHADERLANGUAGE_MSL) {
        desc.vertex_func.entry = "main0";
        desc.fragment_func.entry = "main0";
    }
    sg_shader object = sg_make_shader(&desc);
    if (sg_query_shader_state(object) != SG_RESOURCESTATE_VALID) {
        record_allocation_failure(r);
        return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY, "shader creation failed");
    }
    Handle h = shader_pool.add(Shader{r, object, language});
    if (!h) {
        sg_destroy_shader(object);
        record_allocation_failure(r);
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "shader pool full");
    }
    record_resource_created(r);
    *out = h;
    return NKGPU_OK;
}
nkgpu_result nkgpu_shader_destroy(nkgpu_renderer r, nkgpu_shader h) {
    auto *s = shader_pool.get(h);
    if (!renderer_pool.get(r) || !s || s->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale/foreign shader");
    bool backend_available = false;
    const nkgpu_result ready = prepare_resource_destroy(r, backend_available);
    if (ready != NKGPU_OK)
        return ready;
    if (backend_available && !s->pins)
        sg_destroy_shader(s->value.object);
    record_resource_destroyed(r);
    shader_pool.remove(*s);
    return NKGPU_OK;
}
nkgpu_result nkgpu_shader_begin(nkgpu_renderer r, nkgpu_shader_language language, const char *vs,
                                const char *fs, nkgpu_shader_builder *out) {
    if (!renderer_pool.get(r))
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (!vs || !fs || !out || !shader_language_matches_renderer(r, language))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid shader builder");
    const nkgpu_result idle = require_idle_renderer(r);
    if (idle != NKGPU_OK)
        return idle;
    Handle h = shader_builder_pool.add(ShaderBuilder{});
    if (!h)
        return fail(NKGPU_ERROR_UNKNOWN, "shader builder pool full");
    auto *s = shader_builder_pool.get(h);
    s->value.owner = r;
    s->value.language = language;
    s->value.vertex_source = vs;
    s->value.fragment_source = fs;
    s->value.desc.vertex_func.source = s->value.vertex_source.c_str();
    s->value.desc.fragment_func.source = s->value.fragment_source.c_str();
    if (language == NKGPU_SHADERLANGUAGE_HLSL5) {
        s->value.desc.vertex_func.d3d11_target = "vs_5_0";
        s->value.desc.fragment_func.d3d11_target = "ps_5_0";
    }
    if (language == NKGPU_SHADERLANGUAGE_HLSL5) {
        s->value.desc.vertex_func.entry = "main";
        s->value.desc.fragment_func.entry = "main";
    } else if (language == NKGPU_SHADERLANGUAGE_MSL) {
        s->value.desc.vertex_func.entry = "main0";
        s->value.desc.fragment_func.entry = "main0";
    }
    *out = h;
    return NKGPU_OK;
}

nkgpu_result nkgpu_shader_begin_compute(nkgpu_renderer r, nkgpu_shader_language language,
                                        const char *source, nkgpu_shader_builder *out) {
    if (!renderer_pool.get(r))
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (!source || !out || !shader_language_matches_renderer(r, language))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid compute shader builder");
    const nkgpu_result idle = require_idle_renderer(r);
    if (idle != NKGPU_OK)
        return idle;
    Handle h = shader_builder_pool.add(ShaderBuilder{});
    if (!h)
        return fail(NKGPU_ERROR_UNKNOWN, "shader builder pool full");
    auto *s = shader_builder_pool.get(h);
    s->value.owner = r;
    s->value.language = language;
    s->value.compute_source = source;
    s->value.desc.compute_func.source = s->value.compute_source.c_str();
    if (language == NKGPU_SHADERLANGUAGE_HLSL5) {
        s->value.desc.compute_func.d3d11_target = "cs_5_0";
        s->value.desc.compute_func.entry = "main";
    } else if (language == NKGPU_SHADERLANGUAGE_MSL) {
        s->value.desc.compute_func.entry = "main0";
    }
    *out = h;
    return NKGPU_OK;
}

nkgpu_result nkgpu_shader_compute_threads(nkgpu_shader_builder h, uint32_t x, uint32_t y,
                                          uint32_t z) {
    const uint64_t thread_count = uint64_t(x) * uint64_t(y) * uint64_t(z);
    auto *s = shader_builder_pool.get(h);
    if (!s || s->value.compute_source.empty() || !x || !y || !z ||
        x > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
        y > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
        z > static_cast<uint32_t>(std::numeric_limits<int>::max()) || thread_count % 32 != 0)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid compute threadgroup dimensions");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    s->value.desc.mtl_threads_per_threadgroup.x = static_cast<int>(x);
    s->value.desc.mtl_threads_per_threadgroup.y = static_cast<int>(y);
    s->value.desc.mtl_threads_per_threadgroup.z = static_cast<int>(z);
    return NKGPU_OK;
}

nkgpu_result nkgpu_shader_attribute(nkgpu_shader_builder h, uint32_t location,
                                    const char *glsl_name, const char *hlsl_semantic,
                                    uint32_t hlsl_semantic_index) {
    auto *s = shader_builder_pool.get(h);
    if (!s || location >= SG_MAX_VERTEX_ATTRIBUTES || hlsl_semantic_index > UINT8_MAX ||
        (s->value.language == NKGPU_SHADERLANGUAGE_GLSL && (!glsl_name || !*glsl_name)) ||
        (s->value.language == NKGPU_SHADERLANGUAGE_HLSL5 && (!hlsl_semantic || !*hlsl_semantic)))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid shader vertex attribute");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    auto &attribute = s->value.desc.attrs[location];
    if (glsl_name) {
        s->value.glsl_attribute_names[location] = glsl_name;
        attribute.glsl_name = s->value.glsl_attribute_names[location].c_str();
    }
    if (hlsl_semantic) {
        s->value.hlsl_semantic_names[location] = hlsl_semantic;
        attribute.hlsl_sem_name = s->value.hlsl_semantic_names[location].c_str();
        attribute.hlsl_sem_index = static_cast<uint8_t>(hlsl_semantic_index);
    }
    return NKGPU_OK;
}

nkgpu_result nkgpu_shader_uniform_block(nkgpu_shader_builder h, uint32_t slot,
                                        nkgpu_shader_stage stage, uint32_t size) {
    auto *s = shader_builder_pool.get(h);
    sg_shader_stage converted{};
    if (!s || slot >= SG_MAX_UNIFORMBLOCK_BINDSLOTS || !size ||
        !convert_shader_stage(stage, converted))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid uniform block");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    auto &b = s->value.desc.uniform_blocks[slot];
    b.stage = converted;
    b.size = size;
    b.layout = SG_UNIFORMLAYOUT_STD140;
    b.hlsl_register_b_n = static_cast<uint8_t>(slot);
    b.msl_buffer_n = static_cast<uint8_t>(slot);
    return NKGPU_OK;
}
nkgpu_result nkgpu_shader_uniform(nkgpu_shader_builder h, uint32_t block, uint32_t member,
                                  const char *name, nkgpu_uniform_type type, uint32_t count) {
    auto *s = shader_builder_pool.get(h);
    auto converted = convert_uniform(type);
    if (!s || block >= SG_MAX_UNIFORMBLOCK_BINDSLOTS || member >= SG_MAX_UNIFORMBLOCK_MEMBERS ||
        !name || converted == SG_UNIFORMTYPE_INVALID)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid shader uniform");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    s->value.uniform_names[block][member] = name;
    auto &u = s->value.desc.uniform_blocks[block].glsl_uniforms[member];
    u.glsl_name = s->value.uniform_names[block][member].c_str();
    u.type = converted;
    u.array_count = count ? count : 1;
    return NKGPU_OK;
}
nkgpu_result nkgpu_shader_texture(nkgpu_shader_builder h, uint32_t view_slot, uint32_t sampler_slot,
                                  nkgpu_shader_stage stage, const char *name) {
    return nkgpu_shader_texture_type(h, view_slot, sampler_slot, stage, NKGPU_IMAGETYPE_2D, name);
}

nkgpu_result nkgpu_shader_texture_type(nkgpu_shader_builder h, uint32_t view_slot,
                                       uint32_t sampler_slot, nkgpu_shader_stage stage,
                                       nkgpu_image_type image_type, const char *name) {
    sg_shader_stage converted{};
    sg_image_type converted_image_type{};
    auto *s = shader_builder_pool.get(h);
    if (!s || view_slot >= SG_MAX_VIEW_BINDSLOTS || sampler_slot >= SG_MAX_SAMPLER_BINDSLOTS ||
        view_slot >= SG_MAX_TEXTURE_SAMPLER_PAIRS || !name ||
        !convert_shader_stage(stage, converted) ||
        !convert_image_type(image_type, converted_image_type))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid shader texture binding");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    s->value.desc.views[view_slot].texture.stage = converted;
    s->value.desc.views[view_slot].texture.image_type = converted_image_type;
    s->value.desc.views[view_slot].texture.sample_type = SG_IMAGESAMPLETYPE_FLOAT;
    s->value.desc.views[view_slot].texture.hlsl_register_t_n = static_cast<uint8_t>(view_slot);
    s->value.desc.views[view_slot].texture.msl_texture_n = static_cast<uint8_t>(view_slot);
    s->value.desc.samplers[sampler_slot].stage = converted;
    s->value.desc.samplers[sampler_slot].sampler_type = SG_SAMPLERTYPE_FILTERING;
    s->value.desc.samplers[sampler_slot].hlsl_register_s_n = static_cast<uint8_t>(sampler_slot);
    s->value.desc.samplers[sampler_slot].msl_sampler_n = static_cast<uint8_t>(sampler_slot);
    s->value.texture_names[view_slot] = name;
    auto &pair = s->value.desc.texture_sampler_pairs[view_slot];
    pair.stage = converted;
    pair.view_slot = (uint8_t)view_slot;
    pair.sampler_slot = (uint8_t)sampler_slot;
    pair.glsl_name = s->value.texture_names[view_slot].c_str();
    return NKGPU_OK;
}

nkgpu_result nkgpu_shader_storage_buffer(nkgpu_shader_builder h, uint32_t view_slot,
                                         nkgpu_shader_stage stage, uint32_t readonly) {
    auto *s = shader_builder_pool.get(h);
    sg_shader_stage converted{};
    if (!s || view_slot >= SG_MAX_VIEW_BINDSLOTS || readonly > 1 ||
        !convert_shader_stage(stage, converted))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid shader storage-buffer binding");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    auto &binding = s->value.desc.views[view_slot].storage_buffer;
    binding.stage = converted;
    binding.readonly = readonly != 0;
    binding.hlsl_register_t_n = static_cast<uint8_t>(view_slot);
    binding.hlsl_register_u_n = static_cast<uint8_t>(view_slot);
    binding.msl_buffer_n = static_cast<uint8_t>(8u + view_slot);
    binding.wgsl_group1_binding_n = static_cast<uint8_t>(view_slot);
    binding.spirv_set1_binding_n = static_cast<uint8_t>(view_slot);
    binding.glsl_binding_n = static_cast<uint8_t>(view_slot);
    return NKGPU_OK;
}

nkgpu_result nkgpu_shader_storage_image(nkgpu_shader_builder h, uint32_t view_slot,
                                        nkgpu_image_format format, uint32_t writeonly) {
    auto *s = shader_builder_pool.get(h);
    const sg_pixel_format native_format = convert_image_format(format);
    if (!s || view_slot >= SG_MAX_VIEW_BINDSLOTS || native_format == SG_PIXELFORMAT_NONE ||
        image_format_is_depth(format) || writeonly > 1)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid shader storage-image binding");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    auto &binding = s->value.desc.views[view_slot].storage_image;
    binding.stage = SG_SHADERSTAGE_COMPUTE;
    binding.image_type = SG_IMAGETYPE_2D;
    binding.access_format = native_format;
    binding.writeonly = writeonly != 0;
    binding.hlsl_register_u_n = static_cast<uint8_t>(view_slot);
    binding.msl_texture_n = static_cast<uint8_t>(view_slot);
    binding.wgsl_group1_binding_n = static_cast<uint8_t>(view_slot);
    binding.spirv_set1_binding_n = static_cast<uint8_t>(view_slot);
    binding.glsl_binding_n = static_cast<uint8_t>(view_slot);
    return NKGPU_OK;
}

nkgpu_result nkgpu_shader_binding(nkgpu_shader_builder h, const nkgpu_shader_binding_desc *desc) {
    if (!desc || desc->struct_size < sizeof(nkgpu_shader_binding_desc))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid shader binding descriptor");
    switch (desc->kind) {
    case NKGPU_SHADERBINDING_SAMPLED_IMAGE:
        return nkgpu_shader_texture_type(h, desc->slot, desc->secondary_slot, desc->stage,
                                         desc->image_type, desc->name);
    case NKGPU_SHADERBINDING_UNIFORM_BLOCK:
        return nkgpu_shader_uniform_block(h, desc->slot, desc->stage, desc->size);
    case NKGPU_SHADERBINDING_STORAGE_BUFFER:
        return nkgpu_shader_storage_buffer(h, desc->slot, desc->stage, desc->readonly);
    case NKGPU_SHADERBINDING_STORAGE_IMAGE:
        return nkgpu_shader_storage_image(h, desc->slot, desc->format, desc->writeonly);
    case NKGPU_SHADERBINDING_SAMPLER: {
        auto *s = shader_builder_pool.get(h);
        sg_shader_stage converted{};
        if (!s || desc->slot >= SG_MAX_SAMPLER_BINDSLOTS ||
            !convert_shader_stage(desc->stage, converted))
            return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid shader sampler binding");
        const nkgpu_result idle = require_idle_renderer(s->value.owner);
        if (idle != NKGPU_OK)
            return idle;
        auto &binding = s->value.desc.samplers[desc->slot];
        binding.stage = converted;
        binding.sampler_type = SG_SAMPLERTYPE_FILTERING;
        binding.hlsl_register_s_n = static_cast<uint8_t>(desc->slot);
        binding.msl_sampler_n = static_cast<uint8_t>(desc->slot);
        return NKGPU_OK;
    }
    default:
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "unknown shader binding kind");
    }
}

nkgpu_result nkgpu_shader_create_from_table(nkgpu_renderer renderer,
                                            const nkgpu_shader_table_entry *entries, uint32_t count,
                                            nkgpu_shader *out) {
    if (!entries || !out || !count)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "a shader table and output are required");
    const auto backend = nkgpu_query_backend(renderer);
    if (!backend)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale shader renderer");
#if defined(__APPLE__) && TARGET_OS_IPHONE
    constexpr bool metal_ios = true;
#else
    constexpr bool metal_ios = false;
#endif
    const auto selection = shader_table_target_for_backend(backend, metal_ios);
    if (!selection.target)
        return fail(NKGPU_ERROR_UNSUPPORTED, "renderer has no shader table target");
    uint32_t targets_seen = 0;
    const nkgpu_shader_table_entry *preferred = nullptr, *fallback = nullptr;
    for (uint32_t i = 0; i < count; ++i) {
        const auto entry_target = entries[i].target;
        if (entry_target < NKGPU_SHADER_TARGET_GLSL410 ||
            entry_target > NKGPU_SHADER_TARGET_GLSL310ES)
            return fail(NKGPU_ERROR_INVALID_ARGUMENT, "shader table has an invalid target");
        const uint32_t bit = 1u << entry_target;
        if (targets_seen & bit)
            return fail(NKGPU_ERROR_INVALID_ARGUMENT, "shader table has a duplicate target");
        targets_seen |= bit;
        if (entry_target == selection.target)
            preferred = &entries[i];
        else if (entry_target == selection.fallback)
            fallback = &entries[i];
    }
    const auto *selected = preferred ? preferred : fallback;
    if (!selected)
        return fail(NKGPU_ERROR_UNSUPPORTED,
                    "shader table has no variant for the renderer backend");
    const auto &entry = *selected;
    if ((entry.attribute_count && !entry.attributes) || (entry.block_count && !entry.blocks) ||
        (entry.uniform_count && !entry.uniforms) || (entry.texture_count && !entry.textures) ||
        (entry.storage_buffer_count && !entry.storage_buffers))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "shader table bindings are missing");
    const bool compute = entry.compute != nullptr;
    if (compute ? (entry.vertex || entry.fragment || entry.attribute_count)
                : (!entry.vertex || !entry.fragment))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT,
                    "a shader table entry needs vertex and fragment sources or one compute source");
    nkgpu_shader_builder builder{};
    auto result =
        compute ? nkgpu_shader_begin_compute(renderer, selection.language, entry.compute, &builder)
                : nkgpu_shader_begin(renderer, selection.language, entry.vertex, entry.fragment,
                                     &builder);
    if (result != NKGPU_OK)
        return result;
    if (compute && (entry.threads_x || entry.threads_y || entry.threads_z))
        result = nkgpu_shader_compute_threads(builder, entry.threads_x, entry.threads_y,
                                              entry.threads_z);
    for (uint32_t j = 0; j < entry.attribute_count && result == NKGPU_OK; ++j) {
        const auto &a = entry.attributes[j];
        result =
            nkgpu_shader_attribute(builder, a.slot, a.glsl_name, a.hlsl_semantic, a.semantic_index);
    }
    for (uint32_t j = 0; j < entry.block_count && result == NKGPU_OK; ++j) {
        const auto &b = entry.blocks[j];
        if (b.binding >= SG_MAX_UNIFORMBLOCK_BINDSLOTS)
            result = fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid uniform block binding");
        else
            result = nkgpu_shader_uniform_block(builder, b.slot, b.stage, b.size);
    }
    for (uint32_t j = 0; j < entry.uniform_count && result == NKGPU_OK; ++j) {
        const auto &u = entry.uniforms[j];
        result = nkgpu_shader_uniform(builder, u.block, u.member, u.name, u.type, u.count);
    }
    for (uint32_t j = 0; j < entry.texture_count && result == NKGPU_OK; ++j) {
        const auto &t = entry.textures[j];
        if (t.view_binding >= SG_MAX_VIEW_BINDSLOTS ||
            t.sampler_binding >= SG_MAX_SAMPLER_BINDSLOTS)
            result = fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid texture or sampler binding");
        else
            result = nkgpu_shader_texture_type(builder, t.view, t.sampler, t.stage, t.type, t.name);
    }
    for (uint32_t j = 0; j < entry.storage_buffer_count && result == NKGPU_OK; ++j) {
        const auto &b = entry.storage_buffers[j];
        result = nkgpu_shader_storage_buffer(builder, b.view, b.stage, b.readonly);
    }
    if (result == NKGPU_OK) {
        shader_table_apply_bindings(&shader_builder_pool.get(builder)->value.desc, &entry);
        result = nkgpu_shader_end(builder, out);
    }
    if (auto *remaining = shader_builder_pool.get(builder))
        shader_builder_pool.remove(*remaining);
    return result;
}

nkgpu_result nkgpu_shader_end(nkgpu_shader_builder h, nkgpu_shader *out) {
    auto *s = shader_builder_pool.get(h);
    if (!s || !out)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale shader builder");
    Handle owner = s->value.owner;
    const nkgpu_result idle = require_idle_renderer(owner);
    if (idle != NKGPU_OK)
        return idle;
    const nkgpu_result activated = activate_renderer(owner);
    if (activated != NKGPU_OK)
        return activated;
    sg_shader object = sg_make_shader(&s->value.desc);
    const nkgpu_shader_language language = s->value.language;
    shader_builder_pool.remove(*s);
    if (sg_query_shader_state(object) != SG_RESOURCESTATE_VALID) {
        record_allocation_failure(owner);
        return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY, "shader creation failed");
    }
    Handle result = shader_pool.add(Shader{owner, object, language});
    if (!result) {
        sg_destroy_shader(object);
        record_allocation_failure(owner);
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "shader pool full");
    }
    record_resource_created(owner);
    *out = result;
    return NKGPU_OK;
}
nkgpu_result nkgpu_pipeline_begin(nkgpu_renderer r, nkgpu_shader shader, uint32_t stride,
                                  nkgpu_pipeline_builder *out) {
    auto *sh = shader_pool.get(shader);
    if (!renderer_pool.get(r))
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (!sh || sh->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign shader");
    if (!out)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid pipeline builder");
    const nkgpu_result idle = require_idle_renderer(r);
    if (idle != NKGPU_OK)
        return idle;
    PipelineBuilder b{};
    b.owner = r;
    b.shader = shader;
    b.desc.shader = sh->value.object;
    b.desc.layout.buffers[0].stride = (int)stride;
    b.desc.depth.pixel_format = renderer_pool.get(r)->value.surface_depth_format;
    b.desc.color_count = 1;
    b.desc.colors[0].pixel_format = renderer_pool.get(r)->value.surface_color_format;
    b.desc.colors[0].write_mask = SG_COLORMASK_RGBA;
    b.desc.sample_count = 1;
    Handle h = pipeline_builder_pool.add(b);
    if (!h)
        return fail(NKGPU_ERROR_UNKNOWN, "builder pool full");
    *out = h;
    return NKGPU_OK;
}
nkgpu_result nkgpu_pipeline_begin_compute(nkgpu_renderer r, nkgpu_shader shader,
                                          nkgpu_pipeline_builder *out) {
    auto *sh = shader_pool.get(shader);
    if (!renderer_pool.get(r))
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (!sh || sh->value.owner != r || !out)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign compute shader");
    const nkgpu_result idle = require_idle_renderer(r);
    if (idle != NKGPU_OK)
        return idle;
    const nkgpu_result activated = activate_renderer(r);
    if (activated != NKGPU_OK)
        return activated;
    if (!selected_api->query_features().compute)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "compute is not supported by this backend");
    PipelineBuilder b{};
    b.owner = r;
    b.shader = shader;
    b.desc.compute = true;
    b.desc.shader = sh->value.object;
    Handle h = pipeline_builder_pool.add(b);
    if (!h)
        return fail(NKGPU_ERROR_UNKNOWN, "builder pool full");
    *out = h;
    return NKGPU_OK;
}
nkgpu_result nkgpu_pipeline_compute(nkgpu_pipeline_builder h) {
    auto *s = pipeline_builder_pool.get(h);
    if (!s)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale pipeline builder");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    const nkgpu_result activated = activate_renderer(s->value.owner);
    if (activated != NKGPU_OK)
        return activated;
    if (!selected_api->query_features().compute)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "compute is not supported by this backend");
    s->value.desc.compute = true;
    s->value.desc.color_count = 0;
    s->value.desc.depth.pixel_format = SG_PIXELFORMAT_NONE;
    return NKGPU_OK;
}
nkgpu_result nkgpu_pipeline_attribute(nkgpu_pipeline_builder h, uint32_t location,
                                      uint32_t buffer_index, uint32_t offset,
                                      nkgpu_vertex_format format) {
    auto *s = pipeline_builder_pool.get(h);
    auto f = convert_format(format);
    if (!s || s->value.desc.compute || location >= SG_MAX_VERTEX_ATTRIBUTES ||
        buffer_index >= SG_MAX_VERTEXBUFFER_BINDSLOTS || f == SG_VERTEXFORMAT_INVALID)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "invalid pipeline attribute");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    auto &a = s->value.desc.layout.attrs[location];
    a.buffer_index = (int)buffer_index;
    a.offset = (int)offset;
    a.format = f;
    return NKGPU_OK;
}
nkgpu_result nkgpu_pipeline_vertex_buffer(nkgpu_pipeline_builder h, uint32_t buffer_index,
                                          uint32_t stride, nkgpu_vertex_step step,
                                          uint32_t step_rate) {
    auto *s = pipeline_builder_pool.get(h);
    if (!s || buffer_index >= SG_MAX_VERTEXBUFFER_BINDSLOTS || !stride ||
        (step != NKGPU_VERTEXSTEP_PER_VERTEX && step != NKGPU_VERTEXSTEP_PER_INSTANCE) ||
        !step_rate)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid pipeline vertex-buffer layout");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    auto &buffer = s->value.desc.layout.buffers[buffer_index];
    buffer.stride = static_cast<int>(stride);
    buffer.step_func = step == NKGPU_VERTEXSTEP_PER_INSTANCE ? SG_VERTEXSTEP_PER_INSTANCE
                                                             : SG_VERTEXSTEP_PER_VERTEX;
    buffer.step_rate = static_cast<int>(step_rate);
    return NKGPU_OK;
}
nkgpu_result nkgpu_pipeline_primitive_type(nkgpu_pipeline_builder h,
                                           nkgpu_primitive_type primitive_type) {
    auto *s = pipeline_builder_pool.get(h);
    if (!s || primitive_type < NKGPU_PRIMITIVETYPE_POINTS ||
        primitive_type > NKGPU_PRIMITIVETYPE_TRIANGLE_STRIP)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid pipeline primitive type");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    s->value.desc.primitive_type = static_cast<sg_primitive_type>(primitive_type + 0);
    return NKGPU_OK;
}
nkgpu_result nkgpu_pipeline_index_type(nkgpu_pipeline_builder h, nkgpu_index_type type) {
    auto *s = pipeline_builder_pool.get(h);
    if (!s || type > NKGPU_INDEXTYPE_UINT32)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid index type");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    s->value.desc.index_type = type == NKGPU_INDEXTYPE_UINT16   ? SG_INDEXTYPE_UINT16
                               : type == NKGPU_INDEXTYPE_UINT32 ? SG_INDEXTYPE_UINT32
                                                                : SG_INDEXTYPE_NONE;
    return NKGPU_OK;
}
nkgpu_result nkgpu_pipeline_depth_stencil(nkgpu_pipeline_builder h, uint32_t enabled) {
    auto *s = pipeline_builder_pool.get(h);
    if (!s || enabled > 1)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid pipeline depth/stencil state");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    const auto *renderer = renderer_pool.get(s->value.owner);
    if (enabled && renderer->value.surface_depth_format == SG_PIXELFORMAT_NONE)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT,
                    "depth/stencil testing requires a surface depth target");
    s->value.desc.depth.pixel_format = enabled ? SG_PIXELFORMAT_DEPTH_STENCIL : SG_PIXELFORMAT_NONE;
    s->value.desc.depth.write_enabled = enabled != 0;
    s->value.desc.depth.compare = enabled ? SG_COMPAREFUNC_LESS_EQUAL : SG_COMPAREFUNC_ALWAYS;
    return NKGPU_OK;
}
nkgpu_result nkgpu_pipeline_depth(nkgpu_pipeline_builder h, const nkgpu_depth_state *state) {
    auto *s = pipeline_builder_pool.get(h);
    if (!s || !state || state->enabled > 1 || state->write_enabled > 1 ||
        convert_compare(state->compare) == _SG_COMPAREFUNC_DEFAULT)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid pipeline depth state");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    const auto *renderer = renderer_pool.get(s->value.owner);
    if (state->enabled && renderer->value.surface_depth_format == SG_PIXELFORMAT_NONE)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "depth state requires a depth target");
    s->value.desc.depth.pixel_format =
        state->enabled ? renderer->value.surface_depth_format : SG_PIXELFORMAT_NONE;
    s->value.desc.depth.compare = convert_compare(state->compare);
    s->value.desc.depth.write_enabled = state->write_enabled != 0;
    s->value.desc.depth.bias = state->bias;
    s->value.desc.depth.bias_slope_scale = state->bias_slope_scale;
    s->value.desc.depth.bias_clamp = state->bias_clamp;
    return NKGPU_OK;
}
nkgpu_result nkgpu_pipeline_blend(nkgpu_pipeline_builder h, const nkgpu_blend_state *state) {
    auto *s = pipeline_builder_pool.get(h);
    if (!s || !state || state->enabled > 1 ||
        convert_blend_op(state->op_rgb) == _SG_BLENDOP_DEFAULT ||
        convert_blend_op(state->op_alpha) == _SG_BLENDOP_DEFAULT ||
        convert_blend_factor(state->src_rgb) == _SG_BLENDFACTOR_DEFAULT ||
        convert_blend_factor(state->dst_rgb) == _SG_BLENDFACTOR_DEFAULT ||
        convert_blend_factor(state->src_alpha) == _SG_BLENDFACTOR_DEFAULT ||
        convert_blend_factor(state->dst_alpha) == _SG_BLENDFACTOR_DEFAULT)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid pipeline blend state");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    auto &blend = s->value.desc.colors[0].blend;
    blend.enabled = state->enabled != 0;
    blend.src_factor_rgb = convert_blend_factor(state->src_rgb);
    blend.dst_factor_rgb = convert_blend_factor(state->dst_rgb);
    blend.op_rgb = convert_blend_op(state->op_rgb);
    blend.src_factor_alpha = convert_blend_factor(state->src_alpha);
    blend.dst_factor_alpha = convert_blend_factor(state->dst_alpha);
    blend.op_alpha = convert_blend_op(state->op_alpha);
    return NKGPU_OK;
}
nkgpu_result nkgpu_pipeline_stencil(nkgpu_pipeline_builder h, const nkgpu_stencil_state *state) {
    auto *s = pipeline_builder_pool.get(h);
    if (!s || !state || state->enabled > 1)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid pipeline stencil state");
    const auto valid_face = [](const nkgpu_stencil_face_state &face) {
        return convert_compare(face.compare) != _SG_COMPAREFUNC_DEFAULT &&
               convert_stencil_op(face.fail_op) != _SG_STENCILOP_DEFAULT &&
               convert_stencil_op(face.depth_fail_op) != _SG_STENCILOP_DEFAULT &&
               convert_stencil_op(face.pass_op) != _SG_STENCILOP_DEFAULT;
    };
    if (state->enabled && (!valid_face(state->front) || !valid_face(state->back)))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid stencil face state");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    auto &stencil = s->value.desc.stencil;
    stencil.enabled = state->enabled != 0;
    stencil.read_mask = state->read_mask;
    stencil.write_mask = state->write_mask;
    stencil.ref = state->reference;
    stencil.front = convert_stencil_face(state->front);
    stencil.back = convert_stencil_face(state->back);
    if (state->enabled && s->value.desc.depth.pixel_format == SG_PIXELFORMAT_NONE)
        s->value.desc.depth.pixel_format = SG_PIXELFORMAT_DEPTH_STENCIL;
    return NKGPU_OK;
}
nkgpu_result nkgpu_pipeline_cull_mode(nkgpu_pipeline_builder h, nkgpu_cull_mode mode,
                                      nkgpu_face_winding winding) {
    auto *s = pipeline_builder_pool.get(h);
    if (!s ||
        (mode != NKGPU_CULLMODE_NONE && mode != NKGPU_CULLMODE_FRONT &&
         mode != NKGPU_CULLMODE_BACK) ||
        (winding != NKGPU_FACEWINDING_CCW && winding != NKGPU_FACEWINDING_CW))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid pipeline cull state");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    s->value.desc.cull_mode = mode == NKGPU_CULLMODE_BACK    ? SG_CULLMODE_BACK
                              : mode == NKGPU_CULLMODE_FRONT ? SG_CULLMODE_FRONT
                                                             : SG_CULLMODE_NONE;
    s->value.desc.face_winding =
        winding == NKGPU_FACEWINDING_CCW ? SG_FACEWINDING_CCW : SG_FACEWINDING_CW;
    return NKGPU_OK;
}
/* sokol reads a zero mask as "default" (all channels); NKGPU_COLORMASK_NONE must write nothing. */
static sg_color_mask convert_color_mask(nkgpu_color_write_mask mask) {
    uint32_t native_mask = SG_COLORMASK_NONE;
    if (mask & NKGPU_COLORMASK_R)
        native_mask |= SG_COLORMASK_R;
    if (mask & NKGPU_COLORMASK_G)
        native_mask |= SG_COLORMASK_G;
    if (mask & NKGPU_COLORMASK_B)
        native_mask |= SG_COLORMASK_B;
    if (mask & NKGPU_COLORMASK_A)
        native_mask |= SG_COLORMASK_A;
    return static_cast<sg_color_mask>(native_mask);
}

nkgpu_result nkgpu_pipeline_color_target(nkgpu_pipeline_builder h, uint32_t color_index,
                                         nkgpu_image_format format,
                                         nkgpu_color_write_mask write_mask,
                                         const nkgpu_blend_state *blend) {
    auto *s = pipeline_builder_pool.get(h);
    const sg_pixel_format native_format = convert_image_format(format);
    if (!s || color_index >= SG_MAX_COLOR_ATTACHMENTS || native_format == SG_PIXELFORMAT_NONE ||
        image_format_is_depth(format) || (write_mask & ~NKGPU_COLORMASK_RGBA))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid pipeline color target");
    if (blend && (blend->enabled > 1 || convert_blend_op(blend->op_rgb) == _SG_BLENDOP_DEFAULT ||
                  convert_blend_op(blend->op_alpha) == _SG_BLENDOP_DEFAULT ||
                  convert_blend_factor(blend->src_rgb) == _SG_BLENDFACTOR_DEFAULT ||
                  convert_blend_factor(blend->dst_rgb) == _SG_BLENDFACTOR_DEFAULT ||
                  convert_blend_factor(blend->src_alpha) == _SG_BLENDFACTOR_DEFAULT ||
                  convert_blend_factor(blend->dst_alpha) == _SG_BLENDFACTOR_DEFAULT))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid pipeline color blend state");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    auto &color = s->value.desc.colors[color_index];
    color.pixel_format = native_format;
    color.write_mask = convert_color_mask(write_mask);
    if (blend) {
        color.blend.enabled = blend->enabled != 0;
        color.blend.src_factor_rgb = convert_blend_factor(blend->src_rgb);
        color.blend.dst_factor_rgb = convert_blend_factor(blend->dst_rgb);
        color.blend.op_rgb = convert_blend_op(blend->op_rgb);
        color.blend.src_factor_alpha = convert_blend_factor(blend->src_alpha);
        color.blend.dst_factor_alpha = convert_blend_factor(blend->dst_alpha);
        color.blend.op_alpha = convert_blend_op(blend->op_alpha);
    }
    s->value.desc.color_count =
        std::max(s->value.desc.color_count, static_cast<int>(color_index + 1));
    return NKGPU_OK;
}
nkgpu_result nkgpu_pipeline_multisample(nkgpu_pipeline_builder h, uint32_t sample_count,
                                        uint32_t alpha_to_coverage) {
    auto *s = pipeline_builder_pool.get(h);
    if (!s || !sample_count || alpha_to_coverage > 1)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid pipeline multisample state");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    s->value.desc.sample_count = static_cast<int>(sample_count);
    s->value.desc.alpha_to_coverage_enabled = alpha_to_coverage != 0;
    return NKGPU_OK;
}
nkgpu_result nkgpu_pipeline_color_write_mask(nkgpu_pipeline_builder h,
                                             nkgpu_color_write_mask mask) {
    auto *s = pipeline_builder_pool.get(h);
    if (!s || (mask & ~NKGPU_COLORMASK_RGBA))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid pipeline color write mask");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    // Every colour target: a pipeline-wide mask that left extra targets writable would let a "write
    // nothing" step (a stencil pass) overwrite them.
    for (auto &color : s->value.desc.colors)
        color.write_mask = convert_color_mask(mask);
    return NKGPU_OK;
}
nkgpu_result nkgpu_pipeline_end(nkgpu_pipeline_builder h, nkgpu_pipeline *out) {
    auto *s = pipeline_builder_pool.get(h);
    if (!s || !out)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale pipeline builder");
    auto owner = s->value.owner;
    const nkgpu_result idle = require_idle_renderer(owner);
    if (idle != NKGPU_OK)
        return idle;
    const nkgpu_result activated = activate_renderer(owner);
    if (activated != NKGPU_OK)
        return activated;
    const sg_pipeline_desc pipeline_desc = s->value.desc;
    const nkgpu_result capabilities = validate_pipeline_capabilities(pipeline_desc);
    if (capabilities != NKGPU_OK) {
        pipeline_builder_pool.remove(*s);
        return capabilities;
    }
    sg_pipeline object = sg_make_pipeline(&pipeline_desc);
    const Handle shader = s->value.shader;
    pipeline_builder_pool.remove(*s);
    if (sg_query_pipeline_state(object) != SG_RESOURCESTATE_VALID) {
        record_allocation_failure(owner);
        return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY, "pipeline creation failed");
    }
    Pipeline pipeline_value{};
    pipeline_value.owner = owner;
    pipeline_value.object = object;
    pipeline_value.shader = shader;
    pipeline_value.desc = pipeline_desc;
    Handle result = pipeline_pool.add(std::move(pipeline_value));
    if (!result) {
        sg_destroy_pipeline(object);
        record_allocation_failure(owner);
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "pipeline pool full");
    }
    record_resource_created(owner);
    *out = result;
    return NKGPU_OK;
}
nkgpu_result nkgpu_pipeline_destroy(nkgpu_renderer r, nkgpu_pipeline h) {
    auto *s = pipeline_pool.get(h);
    if (!renderer_pool.get(r) || !s || s->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale/foreign pipeline");
    bool backend_available = false;
    const nkgpu_result ready = prepare_resource_destroy(r, backend_available);
    if (ready != NKGPU_OK)
        return ready;
    /* A batch may still reference this pipeline; defer its backend destruction. */
    if (backend_available && !s->pins)
        sg_destroy_pipeline(s->value.object);
    record_resource_destroyed(r);
    pipeline_pool.remove(*s);
    return NKGPU_OK;
}
nkgpu_result nkgpu_begin_frame(nkgpu_renderer h) {
    if (auto *pre = renderer_pool.get(h); pre && pre->value.headless)
        return fail(NKGPU_ERROR_UNSUPPORTED, "headless renderer has no window surface; use "
                                             "nkgpu_frame_begin() with offscreen passes");
    const nkgpu_result result = nkgpu_frame_begin(h);
    if (result != NKGPU_OK)
        return result;
    auto *s = renderer_pool.get(h);
    const auto rollback_frame = [&]() {
        if (active_renderer != h)
            return;
        if (s->value.frame_query) {
            if (const nk_sokol_transfer_api *transfer = frame_timing_api(s->value);
                transfer && transfer->timestamp_destroy)
                transfer->timestamp_destroy(s->value.frame_query);
            s->value.frame_query = 0;
        }
        s->value.state = RendererState::Ready;
        s->value.has_frame_target = false;
        s->value.frame_target = {};
        active_renderer = 0;
        close_frame_autorelease_pool();
    };
    nk_surface_frame_target target{};
    target.struct_size = sizeof(target);
    if (nk_surface_get_frame_target(s->value.surface, &target) != NK_OK || target.width <= 0 ||
        target.height <= 0) {
        rollback_frame();
        return fail(NKGPU_ERROR_UNKNOWN, "surface framebuffer is unavailable");
    }
    const nkgpu_result pass = nkgpu_begin_window_pass(h, static_cast<uint32_t>(target.width),
                                                      static_cast<uint32_t>(target.height), 1);
    if (pass != NKGPU_OK)
        rollback_frame();
    return pass;
}
nkgpu_result nkgpu_frame_begin(nkgpu_renderer h) {
    auto *s = renderer_pool.get(h);
    if (!s)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (s->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    if (s->value.state != RendererState::Ready || active_renderer)
        return fail(NKGPU_ERROR_WRONG_STATE, "a renderer frame is already active");
    const bool context_backend = s->value.graphics_api == NK_GRAPHICS_OPENGL ||
                                 s->value.graphics_api == NK_GRAPHICS_OPENGL_ES;
    /* Explicit APIs acquire a drawable only when a window pass actually needs
       one. Offscreen render and copy passes must not consume a presentation
       image merely to start a GPU frame. A renderer the render executor owns
       is made current by activation, from its retained context target: the
       surface is the platform executor's. */
    const bool render_owned_context =
        nk::core::render_executor_physical() && nk_executor_is_current(NK_EXECUTOR_RENDER);
    if (context_backend && !render_owned_context && !s->value.headless) {
        const nk_result current = nk_surface_make_current(s->value.surface);
        if (current != NK_OK) {
            if (current == NK_ERROR_SURFACE_LOST) {
                if (!surface_loss_preserves_context(s->value))
                    mark_renderer_lost(h, s->value);
                return fail(NKGPU_ERROR_DEVICE_LOST, "current: %s", nk_last_error());
            }
            return fail(NKGPU_ERROR_UNKNOWN, "current: %s", nk_last_error());
        }
    }
    const nkgpu_result activated = activate_renderer(h);
    if (activated != NKGPU_OK)
        return activated;
    reset_frame_state(s->value);
    s->value.state = RendererState::FrameActive;
    s->value.has_frame_target = false;
    s->value.frame_target = {};
    s->value.in_pass = false;
    s->value.compute_pass = false;
    s->value.copy_pass = false;
    s->value.bindings = {};
    active_renderer = h;
    open_frame_autorelease_pool();
    begin_frame_timing(s->value);
    return NKGPU_OK;
}

nkgpu_result nkgpu_begin_compute_pass(nkgpu_renderer h) {
    auto *renderer = renderer_pool.get(h);
    if (!renderer)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (renderer->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    if (renderer->value.state != RendererState::FrameActive || renderer->value.in_pass ||
        active_renderer != h)
        return fail(NKGPU_ERROR_WRONG_STATE, "compute pass requires a frame with no active pass");
    const nkgpu_result activated = activate_renderer(h);
    if (activated != NKGPU_OK)
        return activated;
    if (!selected_api->query_features().compute)
        return fail(NKGPU_ERROR_UNSUPPORTED, "compute is not supported by this backend");
    sg_pass pass{};
    pass.compute = true;
    sg_begin_pass(&pass);
    reset_pass_attachment_state(renderer->value);
    renderer->value.in_pass = true;
    renderer->value.compute_pass = true;
    renderer->value.copy_pass = false;
    ++renderer->value.passes;
    renderer->value.pass_width = 0;
    renderer->value.pass_height = 0;
    renderer->value.bindings = {};
    return NKGPU_OK;
}

nkgpu_result nkgpu_begin_copy_pass(nkgpu_renderer h) {
    auto *renderer = renderer_pool.get(h);
    if (!renderer)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (renderer->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    if (renderer->value.state != RendererState::FrameActive || renderer->value.in_pass ||
        active_renderer != h)
        return fail(NKGPU_ERROR_WRONG_STATE, "copy pass requires a frame with no active pass");
    const nkgpu_result activated = activate_renderer(h);
    if (activated != NKGPU_OK)
        return activated;
    if (!selected_api->transfer ||
        (!selected_api->transfer->buffer_copy && !selected_api->transfer->image_copy &&
         !selected_api->transfer->buffer_to_image && !selected_api->transfer->image_to_buffer))
        return fail(NKGPU_ERROR_UNSUPPORTED, "transfer operations are unavailable");
    if (selected_api->transfer->begin_pass && !selected_api->transfer->begin_pass())
        return fail(NKGPU_ERROR_UNKNOWN, "transfer pass could not be started");
    reset_pass_attachment_state(renderer->value);
    renderer->value.in_pass = true;
    renderer->value.compute_pass = false;
    renderer->value.copy_pass = true;
    ++renderer->value.passes;
    renderer->value.pass_width = 0;
    renderer->value.pass_height = 0;
    renderer->value.bindings = {};
    return NKGPU_OK;
}

nkgpu_result nkgpu_frame_begin_with_target(nkgpu_renderer h,
                                           const nk_surface_frame_target *frame_target) {
    if (!frame_target)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "frame target is null");
    return begin_frame_with_target(h, *frame_target);
}

nkgpu_result nkgpu_begin_window_pass(nkgpu_renderer h, uint32_t width, uint32_t height,
                                     uint32_t clear) {
    auto *s = renderer_pool.get(h);
    if (!s || !width || !height || width > INT32_MAX || height > INT32_MAX || clear > 1)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid window-pass arguments");
    if (s->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    if (s->value.state != RendererState::FrameActive || s->value.in_pass || active_renderer != h)
        return fail(NKGPU_ERROR_WRONG_STATE, "window pass requires a frame with no active pass");
    if (s->value.headless)
        return fail(NKGPU_ERROR_UNSUPPORTED,
                    "headless renderer has no window surface; use offscreen render passes");
    const nkgpu_result activated = activate_renderer(h);
    if (activated != NKGPU_OK)
        return activated;
    nk_surface_frame_target target =
        s->value.has_frame_target ? s->value.frame_target : nk_surface_frame_target{};
    if (!s->value.has_frame_target) {
        target.struct_size = sizeof(target);
        if (nk_surface_get_frame_target(s->value.surface, &target) != NK_OK || target.width <= 0 ||
            target.height <= 0) {
            if (nk_surface_make_current(s->value.surface) != NK_OK)
                return fail(NKGPU_ERROR_UNKNOWN, "current: %s", nk_last_error());
            target = {};
            target.struct_size = sizeof(target);
            if (nk_surface_get_frame_target(s->value.surface, &target) != NK_OK)
                return fail(NKGPU_ERROR_UNKNOWN, "surface framebuffer is unavailable");
        }
    }
    if (target.width <= 0 || target.height <= 0)
        return fail(NKGPU_ERROR_UNKNOWN, "surface framebuffer is unavailable");
    if (!target_matches_renderer(s->value, target)) {
        ++s->value.surface_recreations;
        mark_renderer_lost(h, s->value);
        return fail(NKGPU_ERROR_DEVICE_LOST,
                    "surface graphics device changed; recreate the GPU renderer");
    }
    s->value.frame_target = target;
    s->value.has_frame_target = true;
    sg_pass pass{};
    pass.action.colors[0].load_action = clear ? SG_LOADACTION_CLEAR : SG_LOADACTION_LOAD;
    pass.action.colors[0].clear_value = {.025f, .035f, .07f, 1};
    if (s->value.surface_depth_format != SG_PIXELFORMAT_NONE) {
        pass.action.depth = {SG_LOADACTION_CLEAR, SG_STOREACTION_STORE, 1.0f};
        pass.action.stencil = {SG_LOADACTION_CLEAR, SG_STOREACTION_STORE, 0};
    }
    pass.swapchain.width = static_cast<int>(width);
    pass.swapchain.height = static_cast<int>(height);
    pass.swapchain.sample_count = 1;
    pass.swapchain.color_format = s->value.surface_color_format;
    pass.swapchain.depth_format = s->value.surface_depth_format;
    if (target.api == NK_GRAPHICS_D3D11) {
        pass.swapchain.d3d11.render_view =
            reinterpret_cast<const void *>(static_cast<uintptr_t>(target.native_target));
        pass.swapchain.d3d11.depth_stencil_view = reinterpret_cast<const void *>(
            static_cast<uintptr_t>(target.native_depth_stencil_target));
    } else if (target.api == NK_GRAPHICS_METAL) {
        pass.swapchain.metal.current_drawable =
            reinterpret_cast<const void *>(static_cast<uintptr_t>(target.native_present_target));
        pass.swapchain.metal.depth_stencil_texture = reinterpret_cast<const void *>(
            static_cast<uintptr_t>(target.native_depth_stencil_target));
    } else {
        pass.swapchain.gl.framebuffer = static_cast<uint32_t>(target.native_target);
    }
    reset_pass_attachment_state(s->value);
    s->value.pass_color_count = 1;
    s->value.pass_color_formats[0] = s->value.surface_color_format;
    s->value.pass_depth_format = s->value.surface_depth_format;
    sg_begin_pass(&pass);
    s->value.in_pass = true;
    ++s->value.passes;
    s->value.pass_width = static_cast<int32_t>(width);
    s->value.pass_height = static_cast<int32_t>(height);
    s->value.bindings = {};
    return NKGPU_OK;
}
nkgpu_result nkgpu_end_pass(nkgpu_renderer h) {
    auto *renderer = renderer_pool.get(h);
    if (!renderer)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (renderer->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    if (renderer->value.state != RendererState::FrameActive || !renderer->value.in_pass ||
        active_renderer != h)
        return fail(NKGPU_ERROR_WRONG_STATE, "no active pass");
    const nkgpu_result activated = activate_renderer(h);
    if (activated != NKGPU_OK)
        return activated;
    if (renderer->value.copy_pass && renderer->value.api->transfer &&
        renderer->value.api->transfer->end_pass && !renderer->value.api->transfer->end_pass())
        return fail(NKGPU_ERROR_UNKNOWN, "transfer pass could not be completed");
    if (!renderer->value.copy_pass)
        sg_end_pass();
    renderer->value.in_pass = false;
    renderer->value.compute_pass = false;
    renderer->value.copy_pass = false;
    renderer->value.bindings = {};
    return NKGPU_OK;
}
nkgpu_result nkgpu_apply_scissor(nkgpu_renderer h, uint32_t enabled, int32_t x, int32_t y,
                                 int32_t width, int32_t height) {
    auto *renderer = renderer_pool.get(h);
    const nkgpu_result pass = require_active_pass(h);
    if (pass != NKGPU_OK)
        return pass;
    if (enabled > 1 || (enabled && (width < 0 || height < 0)))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid scissor rectangle");
    if (!enabled) {
        sg_apply_scissor_rect(0, 0, renderer->value.pass_width, renderer->value.pass_height, true);
        return NKGPU_OK;
    }
    const int64_t right = static_cast<int64_t>(x) + width;
    const int64_t bottom = static_cast<int64_t>(y) + height;
    const int32_t left_clamped = std::clamp(x, 0, renderer->value.pass_width);
    const int32_t top_clamped = std::clamp(y, 0, renderer->value.pass_height);
    const int32_t right_clamped =
        static_cast<int32_t>(std::clamp<int64_t>(right, 0, renderer->value.pass_width));
    const int32_t bottom_clamped =
        static_cast<int32_t>(std::clamp<int64_t>(bottom, 0, renderer->value.pass_height));
    sg_apply_scissor_rect(left_clamped, top_clamped, std::max(0, right_clamped - left_clamped),
                          std::max(0, bottom_clamped - top_clamped), true);
    return NKGPU_OK;
}
nkgpu_result nkgpu_apply_viewport(nkgpu_renderer h, int32_t x, int32_t y, int32_t width,
                                  int32_t height) {
    const nkgpu_result pass = require_active_pass(h);
    if (pass != NKGPU_OK)
        return pass;
    if (width <= 0 || height <= 0)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid viewport rectangle");
    selected_api->apply_viewport(x, y, width, height, true);
    return NKGPU_OK;
}
nkgpu_result nkgpu_apply_pipeline(nkgpu_renderer r, nkgpu_pipeline h) {
    auto *rs = renderer_pool.get(r);
    auto *p = pipeline_pool.get(h);
    const nkgpu_result pass = require_active_pass(r);
    if (pass != NKGPU_OK)
        return pass;
    if (!rs || !p || p->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "invalid pipeline/frame");
    if (p->value.desc.compute != rs->value.compute_pass)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "pipeline type does not match the active pass");
    if (!p->value.desc.compute) {
        if (p->value.desc.color_count != static_cast<int>(rs->value.pass_color_count) ||
            p->value.desc.sample_count != static_cast<int>(rs->value.pass_sample_count) ||
            p->value.desc.depth.pixel_format != rs->value.pass_depth_format)
            return fail(NKGPU_ERROR_INVALID_ARGUMENT,
                        "pipeline targets do not match the active pass");
        for (int index = 0; index < p->value.desc.color_count; ++index) {
            if (p->value.desc.colors[index].pixel_format != rs->value.pass_color_formats[index])
                return fail(NKGPU_ERROR_INVALID_ARGUMENT,
                            "pipeline color target does not match the active pass");
        }
    }
    // Bindings persist across pipelines within a pass. A pipeline that does not index draws
    // without an index buffer, and sokol rejects the draw when one bound for an earlier indexed
    // draw is still there, so drop it.
    if (p->value.desc.index_type == _SG_INDEXTYPE_DEFAULT ||
        p->value.desc.index_type == SG_INDEXTYPE_NONE) {
        rs->value.bindings.index_buffer = {};
        rs->value.bindings.index_buffer_offset = 0;
    }
    sg_apply_pipeline(p->value.object);
    return NKGPU_OK;
}
nkgpu_result nkgpu_apply_vertex_buffer(nkgpu_renderer r, uint32_t slot, nkgpu_buffer h,
                                       uint32_t offset) {
    auto *rs = renderer_pool.get(r);
    auto *b = buffer_pool.get(h);
    const nkgpu_result pass = require_active_pass(r);
    if (pass != NKGPU_OK)
        return pass;
    if (!rs || !b || b->value.owner != r || slot >= SG_MAX_VERTEXBUFFER_BINDSLOTS)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "invalid buffer/frame");
    rs->value.bindings.vertex_buffers[slot] = b->value.object;
    rs->value.bindings.vertex_buffer_offsets[slot] = (int)offset;
    return NKGPU_OK;
}
nkgpu_result nkgpu_apply_index_buffer(nkgpu_renderer r, nkgpu_buffer h, uint32_t offset) {
    auto *rs = renderer_pool.get(r);
    auto *b = buffer_pool.get(h);
    const nkgpu_result pass = require_active_pass(r);
    if (pass != NKGPU_OK)
        return pass;
    if (!rs || !b || b->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "invalid index buffer/frame");
    rs->value.bindings.index_buffer = b->value.object;
    rs->value.bindings.index_buffer_offset = (int)offset;
    return NKGPU_OK;
}
nkgpu_result nkgpu_uniforms_begin(nkgpu_renderer r, uint32_t size, nkgpu_uniform_builder *out) {
    auto *renderer = renderer_pool.get(r);
    const nkgpu_result live = renderer_live(r, renderer ? &renderer->value : nullptr);
    if (live != NKGPU_OK)
        return live;
    if (!size || !out)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid uniform builder");
    *out = 0;
    uint8_t *data = (uint8_t *)calloc(1, size);
    if (!data)
        return fail(NKGPU_ERROR_UNKNOWN, "allocation failed");
    Handle h = 0;
#if NK_ENABLE_NO_EXCEPTIONS
    h = uniform_builder_pool.add(UniformBuilder{r, data, size});
#else
    try {
        h = uniform_builder_pool.add(UniformBuilder{r, data, size});
    } catch (const std::bad_alloc &) {
        free(data);
        return fail(NKGPU_ERROR_UNKNOWN, "uniform builder allocation failed");
    } catch (...) {
        free(data);
        return fail(NKGPU_ERROR_UNKNOWN, "uniform builder allocation failed");
    }
#endif
    if (!h) {
        free(data);
        return fail(NKGPU_ERROR_UNKNOWN, "uniform builder pool full");
    }
    *out = h;
    return NKGPU_OK;
}
nkgpu_result nkgpu_uniforms_write_f32(nkgpu_uniform_builder h, uint32_t offset, float value) {
    auto *s = uniform_builder_pool.get(h);
    if (!s || offset > s->value.size || s->value.size - offset < sizeof(value))
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale/out-of-range uniform builder");
    memcpy(s->value.data + offset, &value, sizeof(value));
    return NKGPU_OK;
}
nkgpu_result nkgpu_apply_uniform_data(nkgpu_renderer r, uint32_t slot, const uint8_t *data,
                                      uint32_t size) {
    const nkgpu_result pass = require_active_pass(r);
    if (pass != NKGPU_OK)
        return pass;
    if (!data || !size)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "uniform data is empty");
    const sg_range range{data, size};
    sg_apply_uniforms(static_cast<int>(slot), &range);
    return NKGPU_OK;
}
nkgpu_result nkgpu_apply_uniforms(nkgpu_renderer r, uint32_t slot, nkgpu_uniform_builder h) {
    auto *rs = renderer_pool.get(r);
    auto *u = uniform_builder_pool.get(h);
    const nkgpu_result pass = require_active_pass(r);
    if (pass != NKGPU_OK)
        return pass;
    if (!rs || !u || u->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "invalid uniforms/frame");
    sg_range range{u->value.data, u->value.size};
    sg_apply_uniforms((int)slot, &range);
    free(u->value.data);
    uniform_builder_pool.remove(*u);
    return NKGPU_OK;
}
nkgpu_result nkgpu_image_begin(nkgpu_renderer r, uint32_t width, uint32_t height,
                               nkgpu_image_builder *out) {
    if (!width || !height || !out || width > UINT32_MAX / height / 4)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid image builder");
    const nkgpu_result idle = require_idle_renderer(r);
    if (idle != NKGPU_OK)
        return idle;
    uint8_t *data = (uint8_t *)calloc((size_t)width * height, 4);
    if (!data)
        return fail(NKGPU_ERROR_UNKNOWN, "image allocation failed");
    Handle h = image_builder_pool.add(ImageBuilder{r, data, width, height});
    if (!h) {
        free(data);
        return fail(NKGPU_ERROR_UNKNOWN, "image builder pool full");
    }
    *out = h;
    return NKGPU_OK;
}
nkgpu_result nkgpu_image_write_rgba8(nkgpu_image_builder h, uint32_t x, uint32_t y, uint32_t red,
                                     uint32_t green, uint32_t blue, uint32_t alpha) {
    auto *s = image_builder_pool.get(h);
    if (!s || x >= s->value.width || y >= s->value.height || red > 255 || green > 255 ||
        blue > 255 || alpha > 255)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid image pixel write");
    const nkgpu_result idle = require_idle_renderer(s->value.owner);
    if (idle != NKGPU_OK)
        return idle;
    uint8_t *pixel = s->value.data + ((size_t)y * s->value.width + x) * 4;
    pixel[0] = (uint8_t)red;
    pixel[1] = (uint8_t)green;
    pixel[2] = (uint8_t)blue;
    pixel[3] = (uint8_t)alpha;
    return NKGPU_OK;
}

nkgpu_result nkgpu_image_create_desc(nkgpu_renderer r, const nkgpu_image_desc *input,
                                     nkgpu_image *out) {
    if (!input || !out || input->struct_size < sizeof(nkgpu_image_desc))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid image descriptor");
    const nkgpu_image_desc &desc = *input;
    const uint32_t known_usage = NKGPU_IMAGE_SAMPLED | NKGPU_IMAGE_RENDER_TARGET |
                                 NKGPU_IMAGE_DEPTH_STENCIL | NKGPU_IMAGE_STORAGE;
    const sg_pixel_format native_format = convert_image_format(desc.format);
    sg_image_type native_type{};
    if (!convert_image_type(desc.type, native_type))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid image type");
    const uint32_t bytes_per_pixel = image_format_bytes(desc.format);
    nkgpu_image_usage usage = desc.usage ? desc.usage : nkgpu_image_usage{NKGPU_IMAGE_SAMPLED};
    const uint32_t mip_count = desc.mip_count ? desc.mip_count : 1;
    const uint32_t sample_count = desc.sample_count ? desc.sample_count : 1;
    nkgpu_image_type image_type = desc.type;
    uint32_t layer_count = desc.layer_count ? desc.layer_count : 1;
    if (!image_type)
        image_type = layer_count > 1 ? NKGPU_IMAGETYPE_ARRAY : NKGPU_IMAGETYPE_2D;
    if (image_type == NKGPU_IMAGETYPE_CUBE) {
        if (desc.layer_count && desc.layer_count != 6)
            return fail(NKGPU_ERROR_INVALID_ARGUMENT, "cube images require six layers");
        layer_count = 6;
    } else if (image_type == NKGPU_IMAGETYPE_CUBE_ARRAY) {
        if (desc.layer_count && (desc.layer_count < 6 || desc.layer_count % 6))
            return fail(NKGPU_ERROR_INVALID_ARGUMENT,
                        "cube-array images require a multiple of six layers");
        layer_count = desc.layer_count ? desc.layer_count : 6;
    } else if (image_type == NKGPU_IMAGETYPE_2D && layer_count != 1) {
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "2D images require one layer");
    }
    if ((image_type == NKGPU_IMAGETYPE_CUBE || image_type == NKGPU_IMAGETYPE_CUBE_ARRAY) &&
        desc.width != desc.height)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "cube images require square dimensions");
    if (!convert_image_type(image_type, native_type))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid image type");
    if (!desc.width || !desc.height || desc.width > static_cast<uint32_t>(INT32_MAX) ||
        desc.height > static_cast<uint32_t>(INT32_MAX) || !bytes_per_pixel ||
        native_format == SG_PIXELFORMAT_NONE || (usage & ~known_usage) || !mip_count ||
        mip_count > SG_MAX_MIPMAPS || !sample_count ||
        layer_count > static_cast<uint32_t>(INT32_MAX) || desc.dynamic_update > 1 ||
        (!desc.data && desc.data_size) ||
        ((usage & NKGPU_IMAGE_SAMPLED) &&
         !(usage & (NKGPU_IMAGE_RENDER_TARGET | NKGPU_IMAGE_DEPTH_STENCIL | NKGPU_IMAGE_STORAGE)) &&
         !desc.data_size))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid image descriptor values");
    if (image_format_is_depth(desc.format) != ((usage & NKGPU_IMAGE_DEPTH_STENCIL) != 0))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "depth image format and usage do not match");
    if ((usage & NKGPU_IMAGE_DEPTH_STENCIL) && (usage & NKGPU_IMAGE_STORAGE))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "depth-storage images are not portable");
    if ((image_type == NKGPU_IMAGETYPE_CUBE || image_type == NKGPU_IMAGETYPE_CUBE_ARRAY) &&
        (usage & (NKGPU_IMAGE_RENDER_TARGET | NKGPU_IMAGE_DEPTH_STENCIL | NKGPU_IMAGE_STORAGE)))
        return fail(NKGPU_ERROR_UNSUPPORTED, "cube images currently support sampled usage only");
    if (desc.dynamic_update &&
        (usage & (NKGPU_IMAGE_RENDER_TARGET | NKGPU_IMAGE_DEPTH_STENCIL | NKGPU_IMAGE_STORAGE)))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "dynamic images must be sampled images");
    if (desc.dynamic_update && image_type != NKGPU_IMAGETYPE_2D)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "dynamic images must be 2D images");

    uint64_t total_tight_size = 0;
    uint64_t total_source_size = 0;
    for (uint32_t mip = 0; mip < mip_count; ++mip) {
        const uint32_t mip_width = std::max(1u, desc.width >> mip);
        const uint32_t mip_height = std::max(1u, desc.height >> mip);
        const uint64_t tight_row = static_cast<uint64_t>(mip_width) * bytes_per_pixel;
        const uint64_t source_row = mip == 0 && desc.row_pitch ? desc.row_pitch : tight_row;
        const uint64_t tight_level_size = tight_row * mip_height * layer_count;
        const uint64_t source_level_size = source_row * mip_height * layer_count;
        if (source_row < tight_row || total_tight_size > UINT64_MAX - tight_level_size ||
            total_source_size > UINT64_MAX - source_level_size)
            return fail(NKGPU_ERROR_INVALID_ARGUMENT, "image data pitch or size overflow");
        total_tight_size += tight_level_size;
        total_source_size += source_level_size;
    }
    if (total_tight_size > SIZE_MAX || total_source_size > UINT32_MAX ||
        (desc.data_size && desc.data_size != total_source_size) ||
        ((usage & (NKGPU_IMAGE_RENDER_TARGET | NKGPU_IMAGE_DEPTH_STENCIL | NKGPU_IMAGE_STORAGE)) &&
         desc.data_size))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "image data pitch or size is invalid");

    const nkgpu_result access = require_streaming_resource_access(r);
    if (access != NKGPU_OK)
        return access;
    const nkgpu_result activated = activate_renderer(r);
    if (activated != NKGPU_OK)
        return activated;
    const sg_features features = selected_api->query_features();
    const sg_limits limits = selected_api->query_limits();
    if (!selected_api->query_pixelformat)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image format capabilities are unavailable");
    const nkgpu_image_format_support format_support = make_image_format_support(
        desc.format, selected_api->query_pixelformat(native_format), features, limits);
    if ((usage & NKGPU_IMAGE_SAMPLED) && !format_support.sampled)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image format cannot be sampled");
    if ((usage & NKGPU_IMAGE_RENDER_TARGET) && !format_support.render_target)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image format cannot be a color attachment");
    if ((usage & NKGPU_IMAGE_DEPTH_STENCIL) && !format_support.depth_stencil)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image format cannot be a depth attachment");
    if ((usage & NKGPU_IMAGE_STORAGE) && !format_support.storage)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image format cannot be a storage image");
    if (sample_count > 1 && !format_support.multisample)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image format does not support multisampling");
    const int native_max_texture_size =
        image_type == NKGPU_IMAGETYPE_CUBE
            ? limits.max_image_size_cube
            : (image_type == NKGPU_IMAGETYPE_CUBE_ARRAY ? limits.max_image_size_array
                                                        : limits.max_image_size_2d);
    const uint32_t max_texture_size = static_cast<uint32_t>(std::max(0, native_max_texture_size));
    const uint32_t max_array_layers =
        static_cast<uint32_t>(std::max(0, limits.max_image_array_layers));
    const uint32_t max_samples =
        selected_api->query_max_samples
            ? static_cast<uint32_t>(std::max(1, selected_api->query_max_samples()))
            : 1u;
    if (desc.width > max_texture_size || desc.height > max_texture_size ||
        layer_count > max_array_layers || sample_count > max_samples)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image descriptor exceeds backend limits");
    if (consume_image_creation_failure(r))
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "injected image allocation failure");

    std::vector<uint8_t> pixels;
    if (desc.data_size) {
        pixels.resize(static_cast<size_t>(total_tight_size));
        size_t source_offset = 0;
        size_t destination_offset = 0;
        for (uint32_t mip = 0; mip < mip_count; ++mip) {
            const uint32_t mip_width = std::max(1u, desc.width >> mip);
            const uint32_t mip_height = std::max(1u, desc.height >> mip);
            const uint64_t tight_row = static_cast<uint64_t>(mip_width) * bytes_per_pixel;
            const uint64_t source_row = mip == 0 && desc.row_pitch ? desc.row_pitch : tight_row;
            const size_t tight_level_size =
                static_cast<size_t>(tight_row * mip_height * layer_count);
            const size_t source_level_size =
                static_cast<size_t>(source_row * mip_height * layer_count);
            for (uint32_t layer = 0; layer < layer_count; ++layer) {
                for (uint32_t row = 0; row < mip_height; ++row) {
                    const uint8_t *source =
                        desc.data + source_offset +
                        (static_cast<size_t>(layer) * mip_height + row) * source_row;
                    uint8_t *destination =
                        pixels.data() + destination_offset +
                        (static_cast<size_t>(layer) * mip_height + row) * tight_row;
                    memcpy(destination, source, static_cast<size_t>(tight_row));
                }
            }
            source_offset += source_level_size;
            destination_offset += tight_level_size;
        }
    }

    sg_image_desc native_desc{};
    native_desc.width = static_cast<int>(desc.width);
    native_desc.height = static_cast<int>(desc.height);
    native_desc.type = native_type;
    native_desc.num_slices = static_cast<int>(layer_count);
    native_desc.num_mipmaps = static_cast<int>(mip_count);
    native_desc.sample_count = static_cast<int>(sample_count);
    native_desc.pixel_format = native_format;
    /* NativeKit dynamic images are CPU-mirrored and recreated on update, so
       keep the Sokol resource immutable while retaining dynamic_update in the
       NativeKit-side metadata. */
    native_desc.usage = convert_image_usage(usage, false);
    /* Single-sample render targets may be selected as either a source or an
       MSAA resolve destination by a later pass. Creating both view types here
       keeps the portable descriptor small and avoids a second image kind. */
    if ((usage & NKGPU_IMAGE_RENDER_TARGET) && sample_count == 1)
        native_desc.usage.resolve_attachment = true;
    size_t mip_offset = 0;
    for (uint32_t mip = 0; mip < mip_count; ++mip) {
        const uint32_t mip_width = std::max(1u, desc.width >> mip);
        const uint32_t mip_height = std::max(1u, desc.height >> mip);
        const size_t mip_size =
            static_cast<size_t>(mip_width) * mip_height * bytes_per_pixel * layer_count;
        if (!pixels.empty())
            native_desc.data.mip_levels[mip] = {pixels.data() + mip_offset, mip_size};
        mip_offset += mip_size;
    }
    const sg_image object = sg_make_image(&native_desc);
    if (sg_query_image_state(object) != SG_RESOURCESTATE_VALID) {
        record_allocation_failure(r);
        return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY, "image creation failed");
    }

    Image image_value{};
    image_value.owner = r;
    image_value.object = object;
    image_value.width = desc.width;
    image_value.height = desc.height;
    image_value.format = desc.format;
    image_value.usage = usage;
    image_value.type = image_type;
    image_value.mip_count = mip_count;
    image_value.sample_count = sample_count;
    image_value.layer_count = layer_count;
    image_value.dynamic_update = desc.dynamic_update != 0;
    image_value.pixels = std::move(pixels);

    auto make_view = [&](sg_view_desc view_desc, sg_view &out_view) -> bool {
        out_view = sg_make_view(&view_desc);
        return sg_query_view_state(out_view) == SG_RESOURCESTATE_VALID;
    };
    if (usage & NKGPU_IMAGE_SAMPLED) {
        sg_view_desc view_desc{};
        view_desc.texture.image = object;
        if (!make_view(view_desc, image_value.view)) {
            sg_destroy_image(object);
            record_allocation_failure(r);
            return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY, "texture view creation failed");
        }
    }
    if (usage & NKGPU_IMAGE_RENDER_TARGET) {
        sg_view_desc view_desc{};
        view_desc.color_attachment.image = object;
        if (!make_view(view_desc, image_value.color_attachment)) {
            if (image_value.view.id)
                sg_destroy_view(image_value.view);
            sg_destroy_image(object);
            record_allocation_failure(r);
            return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY,
                                 "color attachment view creation failed");
        }
        if (sample_count == 1) {
            view_desc = {};
            view_desc.resolve_attachment.image = object;
            if (!make_view(view_desc, image_value.resolve_attachment)) {
                if (image_value.color_attachment.id)
                    sg_destroy_view(image_value.color_attachment);
                if (image_value.view.id)
                    sg_destroy_view(image_value.view);
                sg_destroy_image(object);
                record_allocation_failure(r);
                return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY,
                                     "resolve attachment view creation failed");
            }
        }
    }
    if (usage & NKGPU_IMAGE_STORAGE) {
        sg_view_desc view_desc{};
        view_desc.storage_image.image = object;
        if (!make_view(view_desc, image_value.storage_image)) {
            destroy_image_backend(image_value);
            record_allocation_failure(r);
            return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY, "storage-image view creation failed");
        }
    }
    if (usage & NKGPU_IMAGE_DEPTH_STENCIL) {
        sg_view_desc view_desc{};
        view_desc.depth_stencil_attachment.image = object;
        if (!make_view(view_desc, image_value.depth_attachment)) {
            if (image_value.resolve_attachment.id)
                sg_destroy_view(image_value.resolve_attachment);
            if (image_value.color_attachment.id)
                sg_destroy_view(image_value.color_attachment);
            if (image_value.view.id)
                sg_destroy_view(image_value.view);
            sg_destroy_image(object);
            record_allocation_failure(r);
            return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY,
                                 "depth attachment view creation failed");
        }
    }

    const Handle handle = image_pool.add(image_value);
    if (!handle) {
        destroy_image_backend(image_value);
        record_allocation_failure(r);
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "image pool full");
    }
    record_resource_created(r, desc.data_size);
    *out = handle;
    return NKGPU_OK;
}

nkgpu_result nkgpu_image_end(nkgpu_image_builder h, nkgpu_image *out) {
    auto *s = image_builder_pool.get(h);
    if (!s || !out)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale image builder");
    const Handle owner = s->value.owner;
    const nkgpu_result idle = require_idle_renderer(owner);
    if (idle != NKGPU_OK)
        return idle;
    const nkgpu_result activated = activate_renderer(owner);
    if (activated != NKGPU_OK)
        return activated;
    if (consume_image_creation_failure(owner)) {
        free(s->value.data);
        image_builder_pool.remove(*s);
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "injected image allocation failure");
    }
    sg_image_desc desc{};
    desc.width = (int)s->value.width;
    desc.height = (int)s->value.height;
    desc.pixel_format = SG_PIXELFORMAT_RGBA8;
    desc.data.mip_levels[0] = {s->value.data, (size_t)s->value.width * s->value.height * 4};
    const sg_image image = sg_make_image(&desc);
    Image image_value{};
    image_value.owner = owner;
    image_value.object = image;
    image_value.width = s->value.width;
    image_value.height = s->value.height;
    image_value.format = NKGPU_IMAGEFORMAT_RGBA8;
    image_value.dynamic_update = false;
    image_value.pixels.assign(s->value.data, s->value.data + static_cast<size_t>(s->value.width) *
                                                                 s->value.height * 4);
    free(s->value.data);
    image_builder_pool.remove(*s);
    if (sg_query_image_state(image) != SG_RESOURCESTATE_VALID) {
        record_allocation_failure(owner);
        return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY, "image creation failed");
    }
    sg_view_desc view_desc{};
    view_desc.texture.image = image;
    const sg_view view = sg_make_view(&view_desc);
    if (sg_query_view_state(view) != SG_RESOURCESTATE_VALID) {
        sg_destroy_image(image);
        record_allocation_failure(owner);
        return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY, "texture view creation failed");
    }
    image_value.view = view;
    Handle result = image_pool.add(image_value);
    if (!result) {
        sg_destroy_view(view);
        sg_destroy_image(image);
        record_allocation_failure(owner);
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "image pool full");
    }
    record_resource_created(owner, image_value.pixels.size());
    *out = result;
    return NKGPU_OK;
}
nkgpu_result nkgpu_image_create(nkgpu_renderer r, uint32_t width, uint32_t height,
                                nkgpu_image_format format, const uint8_t *pixels, uint32_t size,
                                uint32_t dynamic_update, nkgpu_image *out) {
    if (!out || dynamic_update > 1)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid image creation arguments");
    nkgpu_image_desc desc{};
    desc.struct_size = sizeof(desc);
    desc.width = width;
    desc.height = height;
    desc.format = format;
    desc.usage = NKGPU_IMAGE_SAMPLED;
    desc.data = pixels;
    desc.data_size = size;
    desc.dynamic_update = dynamic_update;
    return nkgpu_image_create_desc(r, &desc, out);
}
nkgpu_result nkgpu_image_update(nkgpu_renderer r, nkgpu_image h, uint32_t x, uint32_t y,
                                uint32_t width, uint32_t height, const uint8_t *pixels,
                                uint32_t row_pitch) {
    auto *image = image_pool.get(h);
    if (!renderer_pool.get(r) || !image || image->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign image");
    const uint32_t bytes_per_pixel = image_format_bytes(image->value.format);
    if (!image->value.dynamic_update || !pixels || !width || !height || x > image->value.width ||
        y > image->value.height || width > image->value.width - x ||
        height > image->value.height - y ||
        row_pitch < static_cast<uint64_t>(width) * bytes_per_pixel || !bytes_per_pixel ||
        row_pitch % bytes_per_pixel != 0 || row_pitch > INT32_MAX ||
        image->value.usage != NKGPU_IMAGE_SAMPLED || image->value.sample_count != 1 ||
        image->value.mip_count != 1 || image->value.layer_count != 1)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid image update region");
    const uint64_t source_size = static_cast<uint64_t>(row_pitch) * (height - 1) +
                                 static_cast<uint64_t>(width) * bytes_per_pixel;
    if (source_size > SIZE_MAX)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "image update size overflow");
    const nkgpu_result access = require_streaming_resource_access(r);
    if (access != NKGPU_OK)
        return access;
    const nkgpu_result activated = activate_renderer(r);
    if (activated != NKGPU_OK)
        return activated;
    if (selected_api->update_image_region &&
        selected_api->update_image_region(image->value.object, x, y, width, height, pixels,
                                          row_pitch)) {
        /* The backend updated the subrect in place; patch the CPU shadow in place so any later
           full-image fallback or inspection stays consistent. */
        const size_t full_size =
            static_cast<size_t>(image->value.width) * image->value.height * bytes_per_pixel;
        if (image->value.pixels.size() >= full_size) {
            for (uint32_t row = 0; row < height; ++row) {
                const auto *source = pixels + static_cast<size_t>(row) * row_pitch;
                auto *destination =
                    image->value.pixels.data() +
                    (static_cast<size_t>(y + row) * image->value.width + x) * bytes_per_pixel;
                memcpy(destination, source, static_cast<size_t>(width) * bytes_per_pixel);
            }
        }
        renderer_pool.get(r)->value.upload_bytes +=
            static_cast<uint64_t>(width) * height * bytes_per_pixel;
        return NKGPU_OK;
    }
    std::vector<uint8_t> next_pixels;
    next_pixels = image->value.pixels;
    for (uint32_t row = 0; row < height; ++row) {
        const auto *source = pixels + static_cast<size_t>(row) * row_pitch;
        auto *destination =
            next_pixels.data() +
            (static_cast<size_t>(y + row) * image->value.width + x) * bytes_per_pixel;
        memcpy(destination, source, static_cast<size_t>(width) * bytes_per_pixel);
    }
    sg_image_desc desc{};
    desc.width = static_cast<int>(image->value.width);
    desc.height = static_cast<int>(image->value.height);
    desc.pixel_format = convert_image_format(image->value.format);
    desc.num_slices = static_cast<int>(image->value.layer_count);
    desc.num_mipmaps = static_cast<int>(image->value.mip_count);
    desc.usage = convert_image_usage(image->value.usage, false);
    desc.data.mip_levels[0] = {next_pixels.data(), next_pixels.size()};
    if (consume_image_creation_failure(r))
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "injected image allocation failure");
    const sg_image object = sg_make_image(&desc);
    if (sg_query_image_state(object) != SG_RESOURCESTATE_VALID) {
        record_allocation_failure(r);
        return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY, "updated image creation failed");
    }
    sg_view_desc view_desc{};
    view_desc.texture.image = object;
    const sg_view view = sg_make_view(&view_desc);
    if (sg_query_view_state(view) != SG_RESOURCESTATE_VALID) {
        sg_destroy_image(object);
        record_allocation_failure(r);
        return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY, "updated image view creation failed");
    }
    sg_destroy_view(image->value.view);
    sg_destroy_image(image->value.object);
    image->value.object = object;
    image->value.view = view;
    image->value.pixels = std::move(next_pixels);
    renderer_pool.get(r)->value.upload_bytes +=
        static_cast<uint64_t>(width) * height * bytes_per_pixel;
    return NKGPU_OK;
}
#if defined(__EMSCRIPTEN__)
nkgpu_result nkgpu_image_update_web_source(nkgpu_renderer r, nkgpu_image h, uint32_t source) {
    auto *image = image_pool.get(h);
    if (!renderer_pool.get(r) || !image || image->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign image");
    if (image->value.format != NKGPU_IMAGEFORMAT_RGBA8 || image->value.usage != NKGPU_IMAGE_SAMPLED)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "a web source updates a sampled RGBA8 image");
    const nkgpu_result access = require_streaming_resource_access(r);
    if (access != NKGPU_OK)
        return access;
    const nkgpu_result activated = activate_renderer(r);
    if (activated != NKGPU_OK)
        return activated;
    const sg_gl_image_info info = sg_gl_query_image_info(image->value.object);
    nkgpu_upload_web_source(info.tex[info.active_slot], source, static_cast<int>(image->value.width),
                            static_cast<int>(image->value.height));
    return NKGPU_OK;
}
#endif

nkgpu_result nkgpu_image_destroy(nkgpu_renderer r, nkgpu_image h) {
    auto *s = image_pool.get(h);
    if (!renderer_pool.get(r) || !s || s->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale/foreign image");
    bool backend_available = false;
    const nkgpu_result ready = prepare_resource_destroy(r, backend_available);
    if (ready != NKGPU_OK)
        return ready;
    /* A batch may still reference this image; defer its backend destruction. */
    if (backend_available && !s->pins) {
        destroy_image_backend(s->value);
    }
    record_resource_destroyed(r);
    image_pool.remove(*s);
    return NKGPU_OK;
}

nkgpu_result nkgpu_image_get_graphics_image(nkgpu_renderer r, nkgpu_image h,
                                            nk_graphics_image *out) {
    auto *renderer = renderer_pool.get(r);
    auto *image = image_pool.get(h);
    if (!renderer || !image || image->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign image");
    if (!out)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "graphics-image output is null");
    if (image->value.dynamic_update || !image->value.view.id ||
        !(image->value.usage & NKGPU_IMAGE_SAMPLED) || image->value.layer_count != 1 ||
        image->value.sample_count != 1)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image cannot be published as a graphics image");
    const nkgpu_result idle = require_idle_renderer(r);
    if (idle != NKGPU_OK)
        return idle;
    const nkgpu_result activated = activate_renderer(r);
    if (activated != NKGPU_OK)
        return activated;
    if (!image->value.external_image.id) {
        if (!renderer->value.api->external_image_create)
            return fail(NKGPU_ERROR_UNSUPPORTED, "backend cannot publish graphics images");
        const uint32_t backend_image = renderer->value.api->external_image_create(
            image->value.object, image->value.view, static_cast<int32_t>(image->value.width),
            static_cast<int32_t>(image->value.height));
        if (!backend_image)
            return fail(NKGPU_ERROR_UNKNOWN, "Sokol sampled image registry is full");
        const nk_result registered = nk_core_graphics_image_register(
            renderer->value.graphics_api, renderer->value.device,
            static_cast<int32_t>(image->value.width), static_cast<int32_t>(image->value.height),
            renderer->value.api, backend_image, release_graphics_image,
            &image->value.external_image);
        if (registered != NK_OK) {
            renderer->value.api->external_image_release(backend_image);
            return fail(NKGPU_ERROR_UNKNOWN, "NativeKit graphics image registration failed");
        }
    }
    *out = image->value.external_image;
    return NKGPU_OK;
}

static nkgpu_result require_transfer_access(nkgpu_renderer handle, Renderer **out_renderer) {
    auto *renderer = renderer_pool.get(handle);
    if (!renderer)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (renderer->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    if (active_renderer && active_renderer != handle)
        return fail(NKGPU_ERROR_WRONG_STATE, "another renderer has an active frame");
    if (renderer->value.in_pass && !renderer->value.copy_pass)
        return fail(NKGPU_ERROR_WRONG_STATE, "transfer requires a copy pass boundary");
    const nkgpu_result activated = activate_renderer(handle);
    if (activated != NKGPU_OK)
        return activated;
    if (!renderer->value.api->transfer)
        return fail(NKGPU_ERROR_UNSUPPORTED, "transfer operations are unavailable");
    if (out_renderer)
        *out_renderer = &renderer->value;
    return NKGPU_OK;
}

static bool image_region_dimensions(const Image &image, uint32_t mip_level, uint32_t layer,
                                    uint32_t x, uint32_t y, uint32_t width, uint32_t height,
                                    uint32_t &out_width, uint32_t &out_height) {
    if (mip_level >= image.mip_count || layer >= image.layer_count || !width || !height)
        return false;
    out_width = std::max(1u, image.width >> mip_level);
    out_height = std::max(1u, image.height >> mip_level);
    return x <= out_width && y <= out_height && width <= out_width - x && height <= out_height - y;
}

static uint32_t image_row_pitch(const Image &image, uint32_t width) {
    const uint32_t bytes = image_format_bytes(image.format);
    return bytes && width <= UINT32_MAX / bytes ? width * bytes : 0;
}

static bool image_transfer_shape_supported(const Image &image) {
    return image.type == NKGPU_IMAGETYPE_2D || image.type == NKGPU_IMAGETYPE_ARRAY;
}

static nkgpu_result validate_buffer_copy(const nkgpu_buffer_copy_desc &desc, const Buffer &source,
                                         const Buffer &destination) {
    if (!desc.size || desc.source_offset > source.size ||
        desc.size > source.size - desc.source_offset ||
        desc.destination_offset > destination.size ||
        desc.size > destination.size - desc.destination_offset)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "buffer-copy range is invalid");
    const uint64_t source_end = static_cast<uint64_t>(desc.source_offset) + desc.size;
    const uint64_t destination_end = static_cast<uint64_t>(desc.destination_offset) + desc.size;
    if (desc.source.id == desc.destination.id &&
        static_cast<uint64_t>(desc.source_offset) < destination_end &&
        static_cast<uint64_t>(desc.destination_offset) < source_end)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "overlapping self-buffer copy is unsupported");
    return NKGPU_OK;
}

static nkgpu_result validate_image_copy(const nkgpu_image_copy_desc &desc, const Image &source,
                                        const Image &destination) {
    if (!image_transfer_shape_supported(source) || !image_transfer_shape_supported(destination))
        return fail(NKGPU_ERROR_UNSUPPORTED, "cube image copies are unavailable");
    if (source.format != destination.format || source.sample_count != 1 ||
        destination.sample_count != 1)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "image-copy formats or samples are incompatible");
    uint32_t source_width = 0;
    uint32_t source_height = 0;
    uint32_t destination_width = 0;
    uint32_t destination_height = 0;
    if (!image_region_dimensions(source, desc.source_mip, desc.source_layer, desc.source_x,
                                 desc.source_y, desc.width, desc.height, source_width,
                                 source_height) ||
        !image_region_dimensions(destination, desc.destination_mip, desc.destination_layer,
                                 desc.destination_x, desc.destination_y, desc.width, desc.height,
                                 destination_width, destination_height))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "image-copy region is invalid");
    return NKGPU_OK;
}

nkgpu_result nkgpu_buffer_copy(nkgpu_renderer r, const nkgpu_buffer_copy_desc *desc) {
    if (!desc || desc->struct_size < sizeof(nkgpu_buffer_copy_desc))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid buffer-copy descriptor");
    auto *source = buffer_pool.get(desc->source);
    auto *destination = buffer_pool.get(desc->destination);
    if (!source || !destination || source->value.owner != r || destination->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign buffer-copy handle");
    const nkgpu_result valid = validate_buffer_copy(*desc, source->value, destination->value);
    if (valid != NKGPU_OK)
        return valid;
    Renderer *renderer = nullptr;
    const nkgpu_result access = require_transfer_access(r, &renderer);
    if (access != NKGPU_OK)
        return access;
    if (!renderer->api->transfer->buffer_copy)
        return fail(NKGPU_ERROR_UNSUPPORTED, "buffer copies are unavailable");
    if (!renderer->api->transfer->buffer_copy(source->value.object, desc->source_offset,
                                              destination->value.object, desc->destination_offset,
                                              desc->size))
        return fail(NKGPU_ERROR_UNKNOWN, "buffer copy failed");
    return NKGPU_OK;
}

nkgpu_result nkgpu_image_copy(nkgpu_renderer r, const nkgpu_image_copy_desc *desc) {
    if (!desc || desc->struct_size < sizeof(nkgpu_image_copy_desc))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid image-copy descriptor");
    auto *source = image_pool.get(desc->source);
    auto *destination = image_pool.get(desc->destination);
    if (!source || !destination || source->value.owner != r || destination->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign image-copy handle");
    const nkgpu_result valid = validate_image_copy(*desc, source->value, destination->value);
    if (valid != NKGPU_OK)
        return valid;
    Renderer *renderer = nullptr;
    const nkgpu_result access = require_transfer_access(r, &renderer);
    if (access != NKGPU_OK)
        return access;
    if (!renderer->api->transfer->image_copy)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image copies are unavailable");
    const uint32_t result = renderer->api->transfer->image_copy(
        source->value.object, desc->source_mip, desc->source_layer, desc->source_x, desc->source_y,
        destination->value.object, desc->destination_mip, desc->destination_layer,
        desc->destination_x, desc->destination_y, desc->width, desc->height);
    if (result == NK_SOKOL_TRANSFER_UNSUPPORTED)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image copy is unsupported for this resource shape");
    if (!result)
        return fail(NKGPU_ERROR_UNKNOWN, "image copy failed");
    return NKGPU_OK;
}

static nkgpu_result validate_buffer_image_copy(const nkgpu_buffer_image_copy_desc &desc,
                                               const Buffer &buffer, const Image &image,
                                               uint32_t &row_pitch) {
    if (!image_transfer_shape_supported(image))
        return fail(NKGPU_ERROR_UNSUPPORTED, "cube image transfers are unavailable");
    if (image.sample_count != 1)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT,
                    "buffer-image transfers require single-sample images");
    uint32_t image_width = 0;
    uint32_t image_height = 0;
    if (!image_region_dimensions(image, desc.mip_level, desc.layer, desc.x, desc.y, desc.width,
                                 desc.height, image_width, image_height))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "buffer-image region is invalid");
    row_pitch = desc.row_pitch ? desc.row_pitch : image_row_pitch(image, desc.width);
    const uint32_t tight_pitch = image_row_pitch(image, desc.width);
    const uint32_t bytes = image_format_bytes(image.format);
    if (!row_pitch || !tight_pitch || row_pitch < tight_pitch || row_pitch % bytes != 0)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "buffer-image row pitch is invalid");
    const uint64_t end = static_cast<uint64_t>(desc.buffer_offset) +
                         static_cast<uint64_t>(row_pitch) * (desc.height - 1) + tight_pitch;
    if (end > buffer.size)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "buffer-image range exceeds buffer");
    return NKGPU_OK;
}

nkgpu_result nkgpu_buffer_to_image(nkgpu_renderer r, const nkgpu_buffer_image_copy_desc *desc) {
    if (!desc || desc->struct_size < sizeof(nkgpu_buffer_image_copy_desc))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid buffer-to-image descriptor");
    auto *buffer = buffer_pool.get(desc->buffer);
    auto *image = image_pool.get(desc->image);
    if (!buffer || !image || buffer->value.owner != r || image->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign buffer-image handle");
    uint32_t row_pitch = 0;
    const nkgpu_result valid =
        validate_buffer_image_copy(*desc, buffer->value, image->value, row_pitch);
    if (valid != NKGPU_OK)
        return valid;
    Renderer *renderer = nullptr;
    const nkgpu_result access = require_transfer_access(r, &renderer);
    if (access != NKGPU_OK)
        return access;
    if (!renderer->api->transfer->buffer_to_image)
        return fail(NKGPU_ERROR_UNSUPPORTED, "buffer-to-image copies are unavailable");
    if (!renderer->api->transfer->buffer_to_image(
            buffer->value.object, desc->buffer_offset, row_pitch, image->value.object,
            desc->mip_level, desc->layer, desc->x, desc->y, desc->width, desc->height))
        return fail(NKGPU_ERROR_UNKNOWN, "buffer-to-image copy failed");
    return NKGPU_OK;
}

nkgpu_result nkgpu_image_to_buffer(nkgpu_renderer r, const nkgpu_buffer_image_copy_desc *desc) {
    if (!desc || desc->struct_size < sizeof(nkgpu_buffer_image_copy_desc))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid image-to-buffer descriptor");
    auto *buffer = buffer_pool.get(desc->buffer);
    auto *image = image_pool.get(desc->image);
    if (!buffer || !image || buffer->value.owner != r || image->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign buffer-image handle");
    nkgpu_image_format_support format_support{};
    format_support.struct_size = sizeof(format_support);
    const nkgpu_result format_result =
        nkgpu_query_image_format_support(r, image->value.format, &format_support);
    if (format_result != NKGPU_OK)
        return format_result;
    if (!format_support.readback)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image-to-buffer is unsupported for this format");
    uint32_t row_pitch = 0;
    const nkgpu_result valid =
        validate_buffer_image_copy(*desc, buffer->value, image->value, row_pitch);
    if (valid != NKGPU_OK)
        return valid;
    Renderer *renderer = nullptr;
    const nkgpu_result access = require_transfer_access(r, &renderer);
    if (access != NKGPU_OK)
        return access;
    if (!renderer->api->transfer->image_to_buffer)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image-to-buffer copies are unavailable");
    if (!renderer->api->transfer->image_to_buffer(
            image->value.object, desc->mip_level, desc->layer, desc->x, desc->y, desc->width,
            desc->height, buffer->value.object, desc->buffer_offset, row_pitch))
        return fail(NKGPU_ERROR_UNKNOWN, "image-to-buffer copy failed");
    return NKGPU_OK;
}

nkgpu_result nkgpu_readback_begin_image(nkgpu_renderer r, const nkgpu_image_readback_desc *desc,
                                        nkgpu_readback *out) {
    if (!desc || desc->struct_size < sizeof(nkgpu_image_readback_desc) || !out)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid image readback descriptor");
    *out = 0;
    auto *image = image_pool.get(desc->image);
    if (!image || image->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign readback image");
    nkgpu_image_format_support format_support{};
    format_support.struct_size = sizeof(format_support);
    const nkgpu_result format_result =
        nkgpu_query_image_format_support(r, image->value.format, &format_support);
    if (format_result != NKGPU_OK)
        return format_result;
    if (!format_support.readback)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image readback is unsupported for this format");
    if (!image_transfer_shape_supported(image->value))
        return fail(NKGPU_ERROR_UNSUPPORTED, "cube image readback is unavailable");
    if (image->value.sample_count != 1)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "image readback requires a single-sample image");
    uint32_t image_width = 0;
    uint32_t image_height = 0;
    if (!image_region_dimensions(image->value, desc->mip_level, desc->layer, desc->x, desc->y,
                                 desc->width, desc->height, image_width, image_height))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "readback region is invalid");
    const uint32_t row_pitch = image_row_pitch(image->value, desc->width);
    if (!row_pitch || desc->height > UINT32_MAX / row_pitch)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "readback size is invalid");
    Renderer *renderer = nullptr;
    const nkgpu_result access = require_transfer_access(r, &renderer);
    if (access != NKGPU_OK)
        return access;
    if (!renderer->api->transfer->readback_begin)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image readback is unavailable");
    const uint32_t native =
        renderer->api->transfer->readback_begin(image->value.object, desc->mip_level, desc->layer,
                                                desc->x, desc->y, desc->width, desc->height);
    if (!native)
        return fail(NKGPU_ERROR_UNKNOWN, "image readback allocation failed");
    Readback value{};
    value.owner = r;
    value.native = native;
    value.size = row_pitch * desc->height;
    value.row_pitch = row_pitch;
    value.width = desc->width;
    value.height = desc->height;
    value.buffer = false;
    const Handle handle = readback_pool.add(value);
    if (!handle) {
        renderer->api->transfer->readback_destroy(native);
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "readback pool full");
    }
    *out = handle;
    return NKGPU_OK;
}

nkgpu_result nkgpu_readback_begin_buffer(nkgpu_renderer r, const nkgpu_buffer_readback_desc *desc,
                                         nkgpu_readback *out) {
    if (!desc || desc->struct_size < sizeof(nkgpu_buffer_readback_desc) || !out)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid buffer readback descriptor");
    *out = 0;
    auto *buffer = buffer_pool.get(desc->buffer);
    if (!buffer || buffer->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign readback buffer");
    if (!desc->size || desc->offset > buffer->value.size ||
        desc->size > buffer->value.size - desc->offset)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "buffer readback range is invalid");
    Renderer *renderer = nullptr;
    const nkgpu_result access = require_transfer_access(r, &renderer);
    if (access != NKGPU_OK)
        return access;
    if (!renderer->api->transfer->readback_begin_buffer)
        return fail(NKGPU_ERROR_UNSUPPORTED, "buffer readback is unavailable");
    const uint32_t native = renderer->api->transfer->readback_begin_buffer(
        buffer->value.object, desc->offset, desc->size);
    if (!native)
        return fail(NKGPU_ERROR_UNKNOWN, "buffer readback allocation failed");
    Readback value{};
    value.owner = r;
    value.native = native;
    value.size = desc->size;
    value.row_pitch = desc->size;
    value.width = desc->size;
    value.height = 1;
    value.buffer = true;
    const Handle handle = readback_pool.add(value);
    if (!handle) {
        renderer->api->transfer->readback_destroy(native);
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "readback pool full");
    }
    *out = handle;
    return NKGPU_OK;
}

nkgpu_result nkgpu_readback_query(nkgpu_renderer r, nkgpu_readback h,
                                  nkgpu_readback_info *out_info) {
    auto *readback = readback_pool.get(h);
    if (!out_info)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "readback output is null");
    if (out_info->struct_size < sizeof(nkgpu_readback_info))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "readback output is too small");
    if (!readback || readback->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign readback");
    Renderer *renderer = nullptr;
    const nkgpu_result access = require_transfer_access(r, &renderer);
    if (access != NKGPU_OK)
        return access;
    const nk_sokol_transfer_api *transfer = renderer->api->transfer;
    if (!transfer->readback_status)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image readback is unavailable");
    nkgpu_readback_info info{};
    info.struct_size = sizeof(info);
    info.state = transfer->readback_status(readback->value.native);
    info.size = readback->value.size;
    info.row_pitch = readback->value.row_pitch;
    info.width = readback->value.width;
    info.height = readback->value.height;
    *out_info = info;
    return NKGPU_OK;
}

nkgpu_result nkgpu_readback_read(nkgpu_renderer r, nkgpu_readback h, uint8_t *data, uint32_t size,
                                 uint32_t *out_size) {
    if (!data || !out_size)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid readback output");
    *out_size = 0;
    auto *readback = readback_pool.get(h);
    if (!readback || readback->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign readback");
    if (size < readback->value.size)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "readback output is too small");
    Renderer *renderer = nullptr;
    const nkgpu_result access = require_transfer_access(r, &renderer);
    if (access != NKGPU_OK)
        return access;
    const nk_sokol_transfer_api *transfer = renderer->api->transfer;
    if (!transfer->readback_status || !transfer->readback_read)
        return fail(NKGPU_ERROR_UNSUPPORTED, "image readback is unavailable");
    if (transfer->readback_status(readback->value.native) != NKGPU_READBACK_READY)
        return fail(NKGPU_ERROR_WRONG_STATE, "readback is not ready");
    if (!transfer->readback_read(readback->value.native, data, readback->value.size))
        return fail(NKGPU_ERROR_UNKNOWN, "readback map failed");
    *out_size = readback->value.size;
    return NKGPU_OK;
}

nkgpu_result nkgpu_readback_destroy(nkgpu_renderer r, nkgpu_readback h) {
    auto *readback = readback_pool.get(h);
    if (!renderer_pool.get(r) || !readback || readback->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign readback");
    bool backend_available = false;
    const nkgpu_result ready = prepare_resource_destroy(r, backend_available);
    if (ready != NKGPU_OK)
        return ready;
    if (backend_available && selected_api && selected_api->transfer &&
        selected_api->transfer->readback_destroy)
        selected_api->transfer->readback_destroy(readback->value.native);
    readback_pool.remove(*readback);
    return NKGPU_OK;
}

static nkgpu_result query_timestamp_backend(Renderer &renderer, Timestamp &timestamp,
                                            nkgpu_timestamp_info &out_info) {
    const nk_sokol_transfer_api *transfer = renderer.api->transfer;
    if (!transfer || !transfer->timestamp_supported || !transfer->timestamp_supported() ||
        !transfer->timestamp_status || !transfer->timestamp_elapsed_ns)
        return fail(NKGPU_ERROR_UNSUPPORTED, "GPU timestamps are unavailable");
    out_info = {};
    out_info.struct_size = sizeof(out_info);
    out_info.state = transfer->timestamp_status(timestamp.native);
    if (out_info.state == NKGPU_TIMESTAMP_READY)
        out_info.nanoseconds = transfer->timestamp_elapsed_ns(timestamp.native);
    return NKGPU_OK;
}

nkgpu_result nkgpu_set_frame_timing(nkgpu_renderer r, uint32_t enabled) {
    auto *slot = renderer_pool.get(r);
    if (!slot)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (enabled > 1)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "frame timing takes 0 or 1");
    /* A frame already open keeps its interval; the change applies from the next frame. */
    slot->value.frame_timing = enabled != 0;
    return NKGPU_OK;
}

nkgpu_result nkgpu_get_frame_timing(nkgpu_renderer r, nkgpu_frame_timing *out) {
    auto *slot = renderer_pool.get(r);
    if (!slot || !out)
        return fail(!out ? NKGPU_ERROR_INVALID_ARGUMENT : NKGPU_ERROR_INVALID_HANDLE,
                    "invalid frame timing query");
    nkgpu_frame_timing timing{};
    timing.struct_size = sizeof(timing);
    timing.timed_frames = slot->value.timed_frames;
    timing.last_frame_nanoseconds = slot->value.last_frame_gpu_nanoseconds;
    *out = timing;
    return NKGPU_OK;
}

nkgpu_result nkgpu_timestamp_begin(nkgpu_renderer r, nkgpu_timestamp *out) {
    nkgpu_timestamp_desc desc{};
    desc.struct_size = sizeof(desc);
    return nkgpu_timestamp_begin_desc(r, &desc, out);
}

nkgpu_result nkgpu_timestamp_begin_desc(nkgpu_renderer r, const nkgpu_timestamp_desc *desc,
                                        nkgpu_timestamp *out) {
    if (!desc || desc->struct_size < sizeof(nkgpu_timestamp_desc) || !out)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid timestamp descriptor or output");
    *out = 0;
    Renderer *renderer = renderer_pool.get(r) ? &renderer_pool.get(r)->value : nullptr;
    const nkgpu_result pass = require_active_frame(r);
    if (pass != NKGPU_OK)
        return pass;
    const nk_sokol_transfer_api *transfer = renderer ? renderer->api->transfer : nullptr;
    if (!renderer || !transfer || !transfer->timestamp_supported ||
        !transfer->timestamp_supported() || !transfer->timestamp_begin)
        return fail(NKGPU_ERROR_UNSUPPORTED, "GPU timestamps are unavailable");
    const uint32_t native = transfer->timestamp_begin();
    if (!native)
        return fail(NKGPU_ERROR_UNSUPPORTED, "GPU timestamps are unavailable");
    const Handle handle =
        timestamp_pool.add(Timestamp{r, native, false, desc->label ? desc->label : ""});
    if (!handle) {
        if (transfer->timestamp_destroy)
            transfer->timestamp_destroy(native);
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "timestamp pool full");
    }
    *out = handle;
    return NKGPU_OK;
}

nkgpu_result nkgpu_timestamp_end(nkgpu_renderer r, nkgpu_timestamp h) {
    auto *timestamp = timestamp_pool.get(h);
    if (!timestamp || timestamp->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign timestamp");
    if (timestamp->value.ended)
        return fail(NKGPU_ERROR_WRONG_STATE, "timestamp has already ended");
    const nkgpu_result pass = require_active_frame(r);
    if (pass != NKGPU_OK)
        return pass;
    auto *renderer = renderer_pool.get(r);
    if (!renderer || !renderer->value.api->transfer ||
        !renderer->value.api->transfer->timestamp_end)
        return fail(NKGPU_ERROR_UNSUPPORTED, "GPU timestamps are unavailable");
    if (!renderer->value.api->transfer->timestamp_end(timestamp->value.native))
        return fail(NKGPU_ERROR_UNKNOWN, "GPU timestamp end failed");
    timestamp->value.ended = true;
    return NKGPU_OK;
}

nkgpu_result nkgpu_timestamp_query(nkgpu_renderer r, nkgpu_timestamp h,
                                   nkgpu_timestamp_info *out_info) {
    auto *timestamp = timestamp_pool.get(h);
    if (!out_info)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "timestamp output is null");
    if (out_info->struct_size < sizeof(nkgpu_timestamp_info))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "timestamp output is too small");
    if (!timestamp || timestamp->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign timestamp");
    if (!timestamp->value.ended)
        return fail(NKGPU_ERROR_WRONG_STATE, "timestamp has not ended");
    Renderer *renderer = nullptr;
    const nkgpu_result access = require_transfer_access(r, &renderer);
    if (access != NKGPU_OK)
        return access;
    nkgpu_timestamp_info info{};
    const nkgpu_result queried = query_timestamp_backend(*renderer, timestamp->value, info);
    if (queried != NKGPU_OK)
        return queried;
    *out_info = info;
    return NKGPU_OK;
}

nkgpu_result nkgpu_timestamp_collect(nkgpu_renderer r, const nkgpu_timestamp *timestamps,
                                     uint32_t count, nkgpu_timestamp_result *out_results) {
    if (!renderer_pool.get(r))
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (count > timestamp_pool.slots.size() || (count && (!timestamps || !out_results)))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid timestamp collection arguments");
    for (uint32_t index = 0; index < count; ++index) {
        if (out_results[index].struct_size < sizeof(nkgpu_timestamp_result))
            return fail(NKGPU_ERROR_INVALID_ARGUMENT, "timestamp result output is too small");
        auto *timestamp = timestamp_pool.get(timestamps[index]);
        if (!timestamp || timestamp->value.owner != r)
            return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign timestamp");
        if (!timestamp->value.ended)
            return fail(NKGPU_ERROR_WRONG_STATE, "timestamp has not ended");
    }
    if (!count)
        return NKGPU_OK;
    Renderer *renderer = nullptr;
    const nkgpu_result access = require_transfer_access(r, &renderer);
    if (access != NKGPU_OK)
        return access;
    for (uint32_t index = 0; index < count; ++index) {
        auto *timestamp = timestamp_pool.get(timestamps[index]);
        nkgpu_timestamp_info info{};
        const nkgpu_result queried = query_timestamp_backend(*renderer, timestamp->value, info);
        if (queried != NKGPU_OK)
            return queried;
        out_results[index] = {};
        out_results[index].struct_size = sizeof(nkgpu_timestamp_result);
        out_results[index].timestamp = timestamps[index];
        out_results[index].state = info.state;
        out_results[index].nanoseconds = info.nanoseconds;
    }
    return NKGPU_OK;
}

const char *nkgpu_timestamp_get_label(nkgpu_renderer r, nkgpu_timestamp h) {
    auto *timestamp = timestamp_pool.get(h);
    if (!renderer_pool.get(r) || !timestamp || timestamp->value.owner != r) {
        fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign timestamp");
        return nullptr;
    }
    return timestamp->value.label.c_str();
}

nkgpu_result nkgpu_timestamp_destroy(nkgpu_renderer r, nkgpu_timestamp h) {
    auto *timestamp = timestamp_pool.get(h);
    if (!renderer_pool.get(r) || !timestamp || timestamp->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale or foreign timestamp");
    bool backend_available = false;
    const nkgpu_result ready = prepare_resource_destroy(r, backend_available);
    if (ready != NKGPU_OK)
        return ready;
    if (backend_available && selected_api && selected_api->transfer &&
        selected_api->transfer->timestamp_destroy)
        selected_api->transfer->timestamp_destroy(timestamp->value.native);
    timestamp_pool.remove(*timestamp);
    return NKGPU_OK;
}

nkgpu_result nkgpu_sampler_create(nkgpu_renderer r, nkgpu_filter min_filter,
                                  nkgpu_filter mag_filter, nkgpu_wrap wrap_u, nkgpu_wrap wrap_v,
                                  nkgpu_sampler *out) {
    if (!out || min_filter < 1 || min_filter > 2 || mag_filter < 1 || mag_filter > 2 ||
        wrap_u < 1 || wrap_u > 2 || wrap_v < 1 || wrap_v > 2)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid sampler arguments");
    const nkgpu_result access = require_streaming_resource_access(r);
    if (access != NKGPU_OK)
        return access;
    const nkgpu_result activated = activate_renderer(r);
    if (activated != NKGPU_OK)
        return activated;
    sg_sampler_desc desc{};
    desc.min_filter = min_filter == NKGPU_FILTER_LINEAR ? SG_FILTER_LINEAR : SG_FILTER_NEAREST;
    desc.mag_filter = mag_filter == NKGPU_FILTER_LINEAR ? SG_FILTER_LINEAR : SG_FILTER_NEAREST;
    desc.wrap_u = wrap_u == NKGPU_WRAP_CLAMP_TO_EDGE ? SG_WRAP_CLAMP_TO_EDGE : SG_WRAP_REPEAT;
    desc.wrap_v = wrap_v == NKGPU_WRAP_CLAMP_TO_EDGE ? SG_WRAP_CLAMP_TO_EDGE : SG_WRAP_REPEAT;
    const sg_sampler sampler = sg_make_sampler(&desc);
    if (sg_query_sampler_state(sampler) != SG_RESOURCESTATE_VALID) {
        record_allocation_failure(r);
        return fail_creation(NKGPU_ERROR_OUT_OF_MEMORY, "sampler creation failed");
    }
    Handle result = sampler_pool.add(Sampler{r, sampler});
    if (!result) {
        sg_destroy_sampler(sampler);
        record_allocation_failure(r);
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "sampler pool full");
    }
    record_resource_created(r);
    *out = result;
    return NKGPU_OK;
}
nkgpu_result nkgpu_sampler_destroy(nkgpu_renderer r, nkgpu_sampler h) {
    auto *s = sampler_pool.get(h);
    if (!renderer_pool.get(r) || !s || s->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale/foreign sampler");
    bool backend_available = false;
    const nkgpu_result ready = prepare_resource_destroy(r, backend_available);
    if (ready != NKGPU_OK)
        return ready;
    /* A batch may still reference this sampler; defer its backend destruction. */
    if (backend_available && !s->pins)
        sg_destroy_sampler(s->value.object);
    record_resource_destroyed(r);
    sampler_pool.remove(*s);
    return NKGPU_OK;
}
nkgpu_result nkgpu_apply_image(nkgpu_renderer r, uint32_t slot, nkgpu_image h) {
    auto *rs = renderer_pool.get(r);
    auto *image = image_pool.get(h);
    const nkgpu_result pass = require_active_pass(r);
    if (pass != NKGPU_OK)
        return pass;
    if (!rs || !image || image->value.owner != r || slot >= SG_MAX_VIEW_BINDSLOTS ||
        !image->value.view.id || !(image->value.usage & NKGPU_IMAGE_SAMPLED))
        return fail(NKGPU_ERROR_INVALID_HANDLE, "invalid image/frame");
    rs->value.bindings.views[slot] = image->value.view;
    return NKGPU_OK;
}
nkgpu_result nkgpu_apply_storage_buffer(nkgpu_renderer r, uint32_t slot, nkgpu_buffer h) {
    auto *rs = renderer_pool.get(r);
    auto *buffer = buffer_pool.get(h);
    const nkgpu_result pass = require_active_pass(r);
    if (pass != NKGPU_OK)
        return pass;
    if (!rs || !buffer || buffer->value.owner != r || slot >= SG_MAX_VIEW_BINDSLOTS ||
        !buffer->value.storage_view.id || !(buffer->value.usage & NKGPU_BUFFER_STORAGE))
        return fail(NKGPU_ERROR_INVALID_HANDLE, "invalid storage-buffer/frame");
    rs->value.bindings.views[slot] = buffer->value.storage_view;
    return NKGPU_OK;
}
nkgpu_result nkgpu_apply_storage_image(nkgpu_renderer r, uint32_t slot, nkgpu_image h) {
    auto *rs = renderer_pool.get(r);
    auto *image = image_pool.get(h);
    const nkgpu_result pass = require_active_pass(r);
    if (pass != NKGPU_OK)
        return pass;
    if (!rs || !rs->value.compute_pass || !image || image->value.owner != r ||
        slot >= SG_MAX_VIEW_BINDSLOTS || !image->value.storage_image.id ||
        !(image->value.usage & NKGPU_IMAGE_STORAGE))
        return fail(NKGPU_ERROR_INVALID_HANDLE, "invalid storage-image/frame");
    rs->value.bindings.views[slot] = image->value.storage_image;
    return NKGPU_OK;
}
/*
 * Resolves an external graphics image to a backend view, rejecting images that
 * belong to another runtime or device. Shared by the immediate and batch paths
 * so both apply the same validation.
 */
static nkgpu_result resolve_graphics_image(Renderer &renderer, uint32_t slot,
                                           nk_graphics_image image, sg_view &out_view) {
    if (!image.id || slot >= SG_MAX_VIEW_BINDSLOTS)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid graphics-image binding");
    if (!renderer.api->external_image_resolve)
        return fail(NKGPU_ERROR_UNKNOWN, "external graphics images are unavailable");
    nk_graphics_image_info info{};
    info.struct_size = sizeof(info);
    const void *runtime = nullptr;
    uint64_t backend_image = 0;
    sg_view view{};
    int32_t width = 0;
    int32_t height = 0;
    if (nk_core_graphics_image_get_backend(image, &info, &runtime, &backend_image) != NK_OK ||
        runtime != renderer.api || info.api != renderer.graphics_api ||
        info.device.id != renderer.device.id || !backend_image ||
        !renderer.api->external_image_resolve(static_cast<uint32_t>(backend_image), &view, &width,
                                              &height) ||
        !view.id || width <= 0 || height <= 0)
        return fail(NKGPU_ERROR_INVALID_HANDLE,
                    "graphics image belongs to another runtime or device");
    out_view = view;
    return NKGPU_OK;
}
nkgpu_result nkgpu_apply_graphics_image(nkgpu_renderer r, uint32_t slot, nk_graphics_image image) {
    auto *renderer = renderer_pool.get(r);
    const nkgpu_result pass = require_active_pass(r);
    if (pass != NKGPU_OK)
        return pass;
    if (!renderer)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    sg_view view{};
    const nkgpu_result resolved = resolve_graphics_image(renderer->value, slot, image, view);
    if (resolved != NKGPU_OK)
        return resolved;
    renderer->value.bindings.views[slot] = view;
    return NKGPU_OK;
}
nkgpu_result nkgpu_apply_sampler(nkgpu_renderer r, uint32_t slot, nkgpu_sampler h) {
    auto *rs = renderer_pool.get(r);
    auto *sampler = sampler_pool.get(h);
    const nkgpu_result pass = require_active_pass(r);
    if (pass != NKGPU_OK)
        return pass;
    if (!rs || !sampler || sampler->value.owner != r || slot >= SG_MAX_SAMPLER_BINDSLOTS)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "invalid sampler/frame");
    rs->value.bindings.samplers[slot] = sampler->value.object;
    return NKGPU_OK;
}
nkgpu_result nkgpu_draw(nkgpu_renderer r, uint32_t base, uint32_t count, uint32_t instances) {
    auto *rs = renderer_pool.get(r);
    const nkgpu_result pass = require_active_pass(r);
    if (pass != NKGPU_OK)
        return pass;
    if (!rs || rs->value.compute_pass || !count || !instances)
        return fail(NKGPU_ERROR_WRONG_STATE, "invalid draw/frame");
    sg_apply_bindings(&rs->value.bindings);
    sg_draw((int)base, (int)count, (int)instances);
    ++rs->value.draw_calls;
    return NKGPU_OK;
}
nkgpu_result nkgpu_draw_ex(nkgpu_renderer r, uint32_t base, uint32_t count, uint32_t instances,
                           uint32_t base_vertex, uint32_t base_instance) {
    auto *rs = renderer_pool.get(r);
    const nkgpu_result pass = require_active_pass(r);
    if (pass != NKGPU_OK)
        return pass;
    if (!rs || rs->value.compute_pass || !count || !instances)
        return fail(NKGPU_ERROR_WRONG_STATE, "invalid draw/frame");
    sg_apply_bindings(&rs->value.bindings);
    sg_draw_ex((int)base, (int)count, (int)instances, (int)base_vertex, (int)base_instance);
    ++rs->value.draw_calls;
    return NKGPU_OK;
}
uint32_t nkgpu_supports_base_instance(nkgpu_renderer r) {
    auto *slot = renderer_pool.get(r);
    if (!slot || slot->value.state == RendererState::Lost)
        return 0;
    if (activate_renderer(r) != NKGPU_OK)
        return 0;
    return selected_api && selected_api->draw_ex &&
                   selected_api->query_features().draw_base_instance
               ? 1u
               : 0u;
}
uint32_t nkgpu_renderer_is_headless(nkgpu_renderer r) {
    auto *rs = renderer_pool.get(r);
    return rs && rs->value.headless ? 1u : 0u;
}
uint32_t nkgpu_supports_draw_indexed_indirect(nkgpu_renderer r) {
    auto *rs = renderer_pool.get(r);
    return rs && rs->value.state != RendererState::Lost && activate_renderer(r) == NKGPU_OK &&
           selected_api && selected_api->draw_indexed_indirect &&
           selected_api->query_features().compute;
}
uint32_t nkgpu_supports_multi_draw_indexed_indirect(nkgpu_renderer r) {
    return nkgpu_supports_draw_indexed_indirect(r) && selected_api->multi_draw_indexed_indirect;
}

constexpr uint32_t INDEXED_INDIRECT_COMMAND_SIZE = 20;

/* Checks the pass, index binding and command range shared by the indexed indirect draws. */
static nkgpu_result resolve_indirect_commands(nkgpu_renderer r, nkgpu_buffer commands,
                                              uint32_t offset, uint32_t draw_count, uint32_t stride,
                                              sg_buffer &out_buffer) {
    const auto pass = require_active_pass(r);
    if (pass != NKGPU_OK)
        return pass;
    const auto &renderer = renderer_pool.get(r)->value;
    if (renderer.compute_pass || renderer.copy_pass || !renderer.bindings.index_buffer.id ||
        renderer.bindings.index_buffer_offset != 0)
        return fail(NKGPU_ERROR_WRONG_STATE,
                    "indirect draw requires an index buffer at offset zero");
    auto *buffer = buffer_pool.get(commands);
    if (!buffer || buffer->value.owner != r)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "invalid indirect command buffer");
    // Only the last command's own bytes have to fit, not its whole stride.
    const uint64_t bytes =
        draw_count ? uint64_t(draw_count - 1) * stride + INDEXED_INDIRECT_COMMAND_SIZE : 0;
    if (!(buffer->value.usage & NKGPU_BUFFER_STORAGE) || offset % 4 ||
        offset > buffer->value.size || buffer->value.size - offset < bytes)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT,
                    "invalid indexed indirect command range or usage");
    out_buffer = buffer->value.object;
    return NKGPU_OK;
}
nkgpu_result nkgpu_draw_indexed_indirect(nkgpu_renderer r, nkgpu_buffer commands, uint32_t offset) {
    sg_buffer buffer{};
    const auto resolved =
        resolve_indirect_commands(r, commands, offset, 1, INDEXED_INDIRECT_COMMAND_SIZE, buffer);
    if (resolved != NKGPU_OK)
        return resolved;
    if (!selected_api->draw_indexed_indirect || !selected_api->query_features().compute)
        return fail(NKGPU_ERROR_UNSUPPORTED, "indexed indirect draws unavailable");
    auto &renderer = renderer_pool.get(r)->value;
    sg_apply_bindings(&renderer.bindings);
    if (!selected_api->draw_indexed_indirect(buffer, offset, renderer.indirect_barrier))
        return fail(NKGPU_ERROR_WRONG_STATE, "invalid indexed indirect draw state");
    renderer.indirect_barrier = false;
    ++renderer.draw_calls;
    return NKGPU_OK;
}
nkgpu_result nkgpu_multi_draw_indexed_indirect(nkgpu_renderer r, nkgpu_buffer commands,
                                               uint32_t offset, uint32_t draw_count,
                                               uint32_t stride) {
    const auto pass = require_active_pass(r);
    if (pass != NKGPU_OK)
        return pass;
    if (!selected_api->multi_draw_indexed_indirect || !selected_api->query_features().compute)
        return fail(NKGPU_ERROR_UNSUPPORTED, "indexed indirect multi-draws unavailable");
    if (!stride)
        stride = INDEXED_INDIRECT_COMMAND_SIZE;
    if (stride < INDEXED_INDIRECT_COMMAND_SIZE || stride % 4 || stride > INT32_MAX)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid indexed indirect command stride");
    sg_buffer buffer{};
    const auto resolved =
        resolve_indirect_commands(r, commands, offset, draw_count, stride, buffer);
    if (resolved != NKGPU_OK || !draw_count)
        return resolved;
    auto &renderer = renderer_pool.get(r)->value;
    sg_apply_bindings(&renderer.bindings);
    if (!selected_api->multi_draw_indexed_indirect(buffer, offset, draw_count, stride,
                                                   renderer.indirect_barrier))
        return fail(NKGPU_ERROR_WRONG_STATE, "invalid indexed indirect draw state");
    renderer.indirect_barrier = false;
    ++renderer.draw_calls;
    return NKGPU_OK;
}
nkgpu_result nkgpu_dispatch(nkgpu_renderer r, uint32_t x, uint32_t y, uint32_t z) {
    auto *rs = renderer_pool.get(r);
    const nkgpu_result pass = require_active_pass(r);
    if (pass != NKGPU_OK)
        return pass;
    if (!rs || !rs->value.compute_pass || !x || !y || !z || x >= 65536 || y >= 65536 || z >= 65536)
        return fail(NKGPU_ERROR_WRONG_STATE, "invalid compute dispatch/pass");
    sg_apply_bindings(&rs->value.bindings);
    rs->value.indirect_barrier = true;
    sg_dispatch(static_cast<int>(x), static_cast<int>(y), static_cast<int>(z));
    return NKGPU_OK;
}
static uint32_t read_u32(const uint8_t *data) {
    return uint32_t(data[0]) | (uint32_t(data[1]) << 8) | (uint32_t(data[2]) << 16) |
           (uint32_t(data[3]) << 24);
}
static nkgpu_result submit_command(nkgpu_renderer r, uint32_t opcode, const uint8_t *payload,
                                   uint32_t size) {
    switch (opcode) {
    case NKGPU_COMMAND_APPLY_PIPELINE:
        return size == 4 ? nkgpu_apply_pipeline(r, nkgpu_pipeline{read_u32(payload)})
                         : NKGPU_ERROR_INVALID_ARGUMENT;
    case NKGPU_COMMAND_APPLY_VERTEX_BUFFER:
        return size == 12 ? nkgpu_apply_vertex_buffer(r, read_u32(payload),
                                                      nkgpu_buffer{read_u32(payload + 4)},
                                                      read_u32(payload + 8))
                          : NKGPU_ERROR_INVALID_ARGUMENT;
    case NKGPU_COMMAND_APPLY_INDEX_BUFFER:
        return size == 8 ? nkgpu_apply_index_buffer(r, nkgpu_buffer{read_u32(payload)},
                                                    read_u32(payload + 4))
                         : NKGPU_ERROR_INVALID_ARGUMENT;
    case NKGPU_COMMAND_APPLY_IMAGE:
        return size == 8
                   ? nkgpu_apply_image(r, read_u32(payload), nkgpu_image{read_u32(payload + 4)})
                   : NKGPU_ERROR_INVALID_ARGUMENT;
    case NKGPU_COMMAND_APPLY_STORAGE_BUFFER:
        return size == 8 ? nkgpu_apply_storage_buffer(r, read_u32(payload),
                                                      nkgpu_buffer{read_u32(payload + 4)})
                         : NKGPU_ERROR_INVALID_ARGUMENT;
    case NKGPU_COMMAND_APPLY_STORAGE_IMAGE:
        return size == 8 ? nkgpu_apply_storage_image(r, read_u32(payload),
                                                     nkgpu_image{read_u32(payload + 4)})
                         : NKGPU_ERROR_INVALID_ARGUMENT;
    case NKGPU_COMMAND_APPLY_SAMPLER:
        return size == 8
                   ? nkgpu_apply_sampler(r, read_u32(payload), nkgpu_sampler{read_u32(payload + 4)})
                   : NKGPU_ERROR_INVALID_ARGUMENT;
    case NKGPU_COMMAND_APPLY_UNIFORMS: {
        if (size < 8 || size - 8 != read_u32(payload + 4))
            return NKGPU_ERROR_INVALID_ARGUMENT;
        const nkgpu_result pass = require_active_pass(r);
        if (pass != NKGPU_OK)
            return pass;
        sg_range range{payload + 8, size - 8};
        sg_apply_uniforms(read_u32(payload), &range);
        return NKGPU_OK;
    }
    case NKGPU_COMMAND_DRAW:
        return size == 12
                   ? nkgpu_draw(r, read_u32(payload), read_u32(payload + 4), read_u32(payload + 8))
                   : NKGPU_ERROR_INVALID_ARGUMENT;
    case NKGPU_COMMAND_DRAW_EX:
        return size == 20 ? nkgpu_draw_ex(r, read_u32(payload), read_u32(payload + 4),
                                          read_u32(payload + 8), read_u32(payload + 12),
                                          read_u32(payload + 16))
                          : NKGPU_ERROR_INVALID_ARGUMENT;
    case NKGPU_COMMAND_DISPATCH:
        return size == 12 ? nkgpu_dispatch(r, read_u32(payload), read_u32(payload + 4),
                                           read_u32(payload + 8))
                          : NKGPU_ERROR_INVALID_ARGUMENT;
    case NKGPU_COMMAND_COPY_BUFFER: {
        if (size != 20)
            return NKGPU_ERROR_INVALID_ARGUMENT;
        nkgpu_buffer_copy_desc desc{};
        desc.struct_size = sizeof(desc);
        desc.source = nkgpu_buffer{read_u32(payload)};
        desc.source_offset = read_u32(payload + 4);
        desc.destination = nkgpu_buffer{read_u32(payload + 8)};
        desc.destination_offset = read_u32(payload + 12);
        desc.size = read_u32(payload + 16);
        return nkgpu_buffer_copy(r, &desc);
    }
    case NKGPU_COMMAND_COPY_IMAGE: {
        if (size != 48)
            return NKGPU_ERROR_INVALID_ARGUMENT;
        nkgpu_image_copy_desc desc{};
        desc.struct_size = sizeof(desc);
        desc.source = nkgpu_image{read_u32(payload)};
        desc.source_mip = read_u32(payload + 4);
        desc.source_layer = read_u32(payload + 8);
        desc.source_x = read_u32(payload + 12);
        desc.source_y = read_u32(payload + 16);
        desc.destination = nkgpu_image{read_u32(payload + 20)};
        desc.destination_mip = read_u32(payload + 24);
        desc.destination_layer = read_u32(payload + 28);
        desc.destination_x = read_u32(payload + 32);
        desc.destination_y = read_u32(payload + 36);
        desc.width = read_u32(payload + 40);
        desc.height = read_u32(payload + 44);
        return nkgpu_image_copy(r, &desc);
    }
    case NKGPU_COMMAND_COPY_BUFFER_TO_IMAGE:
    case NKGPU_COMMAND_COPY_IMAGE_TO_BUFFER: {
        if (size != 40)
            return NKGPU_ERROR_INVALID_ARGUMENT;
        nkgpu_buffer_image_copy_desc desc{};
        desc.struct_size = sizeof(desc);
        desc.buffer = nkgpu_buffer{read_u32(payload)};
        desc.buffer_offset = read_u32(payload + 4);
        desc.row_pitch = read_u32(payload + 8);
        desc.image = nkgpu_image{read_u32(payload + 12)};
        desc.mip_level = read_u32(payload + 16);
        desc.layer = read_u32(payload + 20);
        desc.x = read_u32(payload + 24);
        desc.y = read_u32(payload + 28);
        desc.width = read_u32(payload + 32);
        desc.height = read_u32(payload + 36);
        return opcode == NKGPU_COMMAND_COPY_BUFFER_TO_IMAGE ? nkgpu_buffer_to_image(r, &desc)
                                                            : nkgpu_image_to_buffer(r, &desc);
    }
    case NKGPU_COMMAND_APPLY_SCISSOR:
        return size == 20 ? nkgpu_apply_scissor(r, read_u32(payload),
                                                static_cast<int32_t>(read_u32(payload + 4)),
                                                static_cast<int32_t>(read_u32(payload + 8)),
                                                static_cast<int32_t>(read_u32(payload + 12)),
                                                static_cast<int32_t>(read_u32(payload + 16)))
                          : NKGPU_ERROR_INVALID_ARGUMENT;
    case NKGPU_COMMAND_APPLY_GRAPHICS_IMAGE:
        return size == 8 ? nkgpu_apply_graphics_image(r, read_u32(payload),
                                                      nk_graphics_image{read_u32(payload + 4)})
                         : NKGPU_ERROR_INVALID_ARGUMENT;
    case NKGPU_COMMAND_APPLY_VIEWPORT:
        return size == 16 ? nkgpu_apply_viewport(r, static_cast<int32_t>(read_u32(payload)),
                                                 static_cast<int32_t>(read_u32(payload + 4)),
                                                 static_cast<int32_t>(read_u32(payload + 8)),
                                                 static_cast<int32_t>(read_u32(payload + 12)))
                          : NKGPU_ERROR_INVALID_ARGUMENT;
    default:
        return NKGPU_ERROR_INVALID_ARGUMENT;
    }
}
nkgpu_result nkgpu_submit_commands(nkgpu_renderer r, const uint8_t *commands, uint32_t size) {
    auto *renderer = renderer_pool.get(r);
    const nkgpu_result pass = require_active_pass(r);
    if (pass != NKGPU_OK)
        return pass;
    if (!renderer)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (!commands || !size)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "empty command stream");
    Renderer &rs = renderer->value;
    bool bindings_dirty = true;
    uint32_t offset = 0;
    while (offset < size) {
        if (size - offset < 8)
            return fail(NKGPU_ERROR_INVALID_ARGUMENT, "truncated command header at %u", offset);
        const uint32_t opcode = read_u32(commands + offset);
        const uint32_t record_size = read_u32(commands + offset + 4);
        if (record_size < 8 || record_size > size - offset)
            return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid command size at %u", offset);
        const uint8_t *payload = commands + offset + 8;
        const uint32_t payload_size = record_size - 8;
        nkgpu_result result = NKGPU_OK;
        switch (opcode) {
        case NKGPU_COMMAND_APPLY_PIPELINE: {
            if (payload_size != 4) {
                result = NKGPU_ERROR_INVALID_ARGUMENT;
                break;
            }
            auto *p = pipeline_pool.get(nkgpu_pipeline{read_u32(payload)});
            if (!p || p->value.owner != r) {
                result = NKGPU_ERROR_INVALID_HANDLE;
                break;
            }
            if (p->value.desc.compute != rs.compute_pass) {
                result = NKGPU_ERROR_INVALID_ARGUMENT;
                break;
            }
            if (!p->value.desc.compute) {
                if (p->value.desc.color_count != static_cast<int>(rs.pass_color_count) ||
                    p->value.desc.sample_count != static_cast<int>(rs.pass_sample_count) ||
                    p->value.desc.depth.pixel_format != rs.pass_depth_format) {
                    result = NKGPU_ERROR_INVALID_ARGUMENT;
                    break;
                }
                for (int index = 0; index < p->value.desc.color_count; ++index) {
                    if (p->value.desc.colors[index].pixel_format != rs.pass_color_formats[index]) {
                        result = NKGPU_ERROR_INVALID_ARGUMENT;
                        break;
                    }
                }
                if (result != NKGPU_OK)
                    break;
            }
            if (p->value.desc.index_type == _SG_INDEXTYPE_DEFAULT ||
                p->value.desc.index_type == SG_INDEXTYPE_NONE) {
                rs.bindings.index_buffer = {};
                rs.bindings.index_buffer_offset = 0;
            }
            sg_apply_pipeline(p->value.object);
            bindings_dirty = true;
            break;
        }
        case NKGPU_COMMAND_APPLY_VERTEX_BUFFER: {
            if (payload_size != 12) {
                result = NKGPU_ERROR_INVALID_ARGUMENT;
                break;
            }
            const uint32_t slot = read_u32(payload);
            auto *b = buffer_pool.get(nkgpu_buffer{read_u32(payload + 4)});
            if (!b || b->value.owner != r || slot >= SG_MAX_VERTEXBUFFER_BINDSLOTS) {
                result = NKGPU_ERROR_INVALID_HANDLE;
                break;
            }
            const int vb_offset = static_cast<int>(read_u32(payload + 8));
            if (rs.bindings.vertex_buffers[slot].id != b->value.object.id ||
                rs.bindings.vertex_buffer_offsets[slot] != vb_offset) {
                rs.bindings.vertex_buffers[slot] = b->value.object;
                rs.bindings.vertex_buffer_offsets[slot] = vb_offset;
                bindings_dirty = true;
            }
            break;
        }
        case NKGPU_COMMAND_APPLY_INDEX_BUFFER: {
            if (payload_size != 8) {
                result = NKGPU_ERROR_INVALID_ARGUMENT;
                break;
            }
            auto *b = buffer_pool.get(nkgpu_buffer{read_u32(payload)});
            if (!b || b->value.owner != r) {
                result = NKGPU_ERROR_INVALID_HANDLE;
                break;
            }
            const int ib_offset = static_cast<int>(read_u32(payload + 4));
            if (rs.bindings.index_buffer.id != b->value.object.id ||
                rs.bindings.index_buffer_offset != ib_offset) {
                rs.bindings.index_buffer = b->value.object;
                rs.bindings.index_buffer_offset = ib_offset;
                bindings_dirty = true;
            }
            break;
        }
        case NKGPU_COMMAND_APPLY_IMAGE: {
            if (payload_size != 8) {
                result = NKGPU_ERROR_INVALID_ARGUMENT;
                break;
            }
            const uint32_t slot = read_u32(payload);
            auto *image = image_pool.get(nkgpu_image{read_u32(payload + 4)});
            if (!image || image->value.owner != r || slot >= SG_MAX_VIEW_BINDSLOTS ||
                !image->value.view.id || !(image->value.usage & NKGPU_IMAGE_SAMPLED)) {
                result = NKGPU_ERROR_INVALID_HANDLE;
                break;
            }
            if (rs.bindings.views[slot].id != image->value.view.id) {
                rs.bindings.views[slot] = image->value.view;
                bindings_dirty = true;
            }
            break;
        }
        case NKGPU_COMMAND_APPLY_SAMPLER: {
            if (payload_size != 8) {
                result = NKGPU_ERROR_INVALID_ARGUMENT;
                break;
            }
            const uint32_t slot = read_u32(payload);
            auto *sampler = sampler_pool.get(nkgpu_sampler{read_u32(payload + 4)});
            if (!sampler || sampler->value.owner != r || slot >= SG_MAX_SAMPLER_BINDSLOTS) {
                result = NKGPU_ERROR_INVALID_HANDLE;
                break;
            }
            if (rs.bindings.samplers[slot].id != sampler->value.object.id) {
                rs.bindings.samplers[slot] = sampler->value.object;
                bindings_dirty = true;
            }
            break;
        }
        case NKGPU_COMMAND_APPLY_UNIFORMS: {
            if (payload_size < 8 || payload_size - 8 != read_u32(payload + 4)) {
                result = NKGPU_ERROR_INVALID_ARGUMENT;
                break;
            }
            sg_range range{payload + 8, payload_size - 8};
            sg_apply_uniforms(read_u32(payload), &range);
            break;
        }
        case NKGPU_COMMAND_DRAW: {
            if (payload_size != 12) {
                result = NKGPU_ERROR_INVALID_ARGUMENT;
                break;
            }
            const uint32_t base = read_u32(payload);
            const uint32_t count = read_u32(payload + 4);
            const uint32_t instances = read_u32(payload + 8);
            if (rs.compute_pass || !count || !instances) {
                result = NKGPU_ERROR_WRONG_STATE;
                break;
            }
            if (bindings_dirty) {
                sg_apply_bindings(&rs.bindings);
                bindings_dirty = false;
            }
            sg_draw(static_cast<int>(base), static_cast<int>(count), static_cast<int>(instances));
            ++rs.draw_calls;
            break;
        }
        case NKGPU_COMMAND_DRAW_EX: {
            if (payload_size != 20) {
                result = NKGPU_ERROR_INVALID_ARGUMENT;
                break;
            }
            const uint32_t base = read_u32(payload);
            const uint32_t count = read_u32(payload + 4);
            const uint32_t instances = read_u32(payload + 8);
            const uint32_t base_vertex = read_u32(payload + 12);
            const uint32_t base_instance = read_u32(payload + 16);
            if (rs.compute_pass || !count || !instances) {
                result = NKGPU_ERROR_WRONG_STATE;
                break;
            }
            if (bindings_dirty) {
                sg_apply_bindings(&rs.bindings);
                bindings_dirty = false;
            }
            sg_draw_ex(static_cast<int>(base), static_cast<int>(count), static_cast<int>(instances),
                       static_cast<int>(base_vertex), static_cast<int>(base_instance));
            ++rs.draw_calls;
            break;
        }
        default:
            result = submit_command(r, opcode, payload, payload_size);
            bindings_dirty = true;
            break;
        }
        if (result != NKGPU_OK)
            return fail(result, "invalid command %u at %u", opcode, offset);
        offset += record_size;
    }
    return NKGPU_OK;
}

nkgpu_result nkgpu_submit_command_stream(nkgpu_renderer renderer,
                                         const nkgpu_command_stream_desc *desc) {
    if (!desc || desc->struct_size < sizeof(nkgpu_command_stream_desc))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid command stream descriptor");
    if (desc->version != NKGPU_COMMAND_STREAM_VERSION_1)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "unsupported command stream version %u",
                    desc->version);
    return nkgpu_submit_commands(renderer, desc->commands, desc->size);
}

/* ------------------------------------------------------------------------- */
/* Sealed submission batches                                                 */
/* ------------------------------------------------------------------------- */

/*
 * Pins one resource handle for a batch. The handle must still resolve, and a
 * second reference to the same slot shares the existing pin instead of
 * stacking a new one.
 */
static bool retain_batch_resource(Batch &batch, uint32_t kind, Handle handle) {
    const uint32_t slot_index = handle & 0xFFFFu;
    if (!slot_index)
        return false;
    /* A batch may only describe work on its own renderer's resources. */
    bool resolvable = false;
    switch (kind) {
    case BufferKind: {
        auto *slot = buffer_pool.get_retained(handle);
        resolvable = slot && slot->value.owner == batch.owner;
        break;
    }
    case PipelineKind: {
        auto *slot = pipeline_pool.get_retained(handle);
        resolvable = slot && slot->value.owner == batch.owner;
        break;
    }
    case ShaderKind: {
        auto *slot = shader_pool.get_retained(handle);
        resolvable = slot && slot->value.owner == batch.owner;
        break;
    }
    case ImageKind: {
        auto *slot = image_pool.get_retained(handle);
        resolvable = slot && slot->value.owner == batch.owner;
        break;
    }
    case SamplerKind: {
        auto *slot = sampler_pool.get_retained(handle);
        resolvable = slot && slot->value.owner == batch.owner;
        break;
    }
    default:
        return false;
    }
    if (!resolvable)
        return false;
    for (const auto &retained : batch.retained)
        if (retained.kind == kind && retained.slot == slot_index)
            return true;
    if (kind == PipelineKind) {
        const auto &pipeline = pipeline_pool.slots[slot_index - 1].value;
        if (pipeline.shader && !retain_batch_resource(batch, ShaderKind, pipeline.shader))
            return false;
    }
    switch (kind) {
    case BufferKind:
        ++buffer_pool.slots[slot_index - 1].pins;
        break;
    case PipelineKind:
        ++pipeline_pool.slots[slot_index - 1].pins;
        break;
    case ShaderKind:
        ++shader_pool.slots[slot_index - 1].pins;
        break;
    case ImageKind:
        ++image_pool.slots[slot_index - 1].pins;
        break;
    case SamplerKind:
        ++sampler_pool.slots[slot_index - 1].pins;
        break;
    default:
        return false;
    }
    batch.retained.push_back(RetainedResource{kind, slot_index});
    return true;
}

/*
 * Retains an external graphics image for a batch. The core handle keeps the
 * image alive, and the same runtime/device validation the immediate path
 * applies runs here so a foreign image is rejected when it is recorded.
 */
static bool retain_batch_graphics_image(Batch &batch, uint32_t slot, uint32_t image_id) {
    auto *renderer = renderer_pool.get(batch.owner);
    if (!renderer)
        return false;
    const nk_graphics_image image{image_id};
    sg_view view{};
    if (resolve_graphics_image(renderer->value, slot, image, view) != NKGPU_OK)
        return false;
    for (const uint32_t retained : batch.retained_images)
        if (retained == image_id)
            return true;
    if (nk_graphics_image_retain(image) != NK_OK)
        return false;
    batch.retained_images.push_back(image_id);
    return true;
}

/* Reports the record that made a batch append fail and returns false. */
static bool invalid_batch_record(uint32_t opcode, uint32_t offset, const char *reason) {
    fail(NKGPU_ERROR_INVALID_ARGUMENT, "batch record %u at %u: %s", opcode, offset, reason);
    return false;
}

/*
 * Validates a packed command stream and retains everything it references. The
 * stream uses the same record format as nkgpu_submit_commands(), so a batch
 * rejects malformed or stale records at append time instead of at submit.
 */
static bool retain_batch_records(Batch &batch, const uint8_t *commands, uint32_t size) {
    uint32_t offset = 0;
    while (offset < size) {
        if (size - offset < 8)
            return invalid_batch_record(0, offset, "truncated header");
        const uint32_t opcode = read_u32(commands + offset);
        const uint32_t record_size = read_u32(commands + offset + 4);
        if (record_size < 8 || record_size > size - offset)
            return invalid_batch_record(opcode, offset, "invalid record size");
        const uint8_t *payload = commands + offset + 8;
        const uint32_t payload_size = record_size - 8;
        switch (opcode) {
        case NKGPU_COMMAND_APPLY_PIPELINE:
            if (payload_size != 4)
                return invalid_batch_record(opcode, offset, "bad pipeline payload");
            if (!retain_batch_resource(batch, PipelineKind, read_u32(payload)))
                return invalid_batch_record(opcode, offset, "unusable pipeline handle");
            break;
        case NKGPU_COMMAND_APPLY_VERTEX_BUFFER:
            if (payload_size != 12 || read_u32(payload) >= SG_MAX_VERTEXBUFFER_BINDSLOTS)
                return invalid_batch_record(opcode, offset, "bad vertex-buffer payload");
            if (!retain_batch_resource(batch, BufferKind, read_u32(payload + 4)))
                return invalid_batch_record(opcode, offset, "unusable vertex buffer");
            break;
        case NKGPU_COMMAND_APPLY_INDEX_BUFFER:
            if (payload_size != 8)
                return invalid_batch_record(opcode, offset, "bad index-buffer payload");
            if (!retain_batch_resource(batch, BufferKind, read_u32(payload)))
                return invalid_batch_record(opcode, offset, "unusable index buffer");
            break;
        case NKGPU_COMMAND_APPLY_IMAGE:
            if (payload_size != 8 || read_u32(payload) >= SG_MAX_VIEW_BINDSLOTS)
                return invalid_batch_record(opcode, offset, "bad image payload");
            if (!retain_batch_resource(batch, ImageKind, read_u32(payload + 4)))
                return invalid_batch_record(opcode, offset, "unusable image");
            break;
        case NKGPU_COMMAND_APPLY_STORAGE_BUFFER:
            if (payload_size != 8 || read_u32(payload) >= SG_MAX_VIEW_BINDSLOTS)
                return invalid_batch_record(opcode, offset, "bad storage-buffer payload");
            if (!retain_batch_resource(batch, BufferKind, read_u32(payload + 4)))
                return invalid_batch_record(opcode, offset, "unusable storage buffer");
            break;
        case NKGPU_COMMAND_APPLY_STORAGE_IMAGE:
            if (payload_size != 8 || read_u32(payload) >= SG_MAX_VIEW_BINDSLOTS)
                return invalid_batch_record(opcode, offset, "bad storage-image payload");
            if (!retain_batch_resource(batch, ImageKind, read_u32(payload + 4)))
                return invalid_batch_record(opcode, offset, "unusable storage image");
            break;
        case NKGPU_COMMAND_APPLY_SAMPLER:
            if (payload_size != 8 || read_u32(payload) >= SG_MAX_SAMPLER_BINDSLOTS)
                return invalid_batch_record(opcode, offset, "bad sampler payload");
            if (!retain_batch_resource(batch, SamplerKind, read_u32(payload + 4)))
                return invalid_batch_record(opcode, offset, "unusable sampler");
            break;
        case NKGPU_COMMAND_APPLY_UNIFORMS:
            if (payload_size < 8 || payload_size - 8 != read_u32(payload + 4))
                return invalid_batch_record(opcode, offset, "bad uniform payload");
            break;
        case NKGPU_COMMAND_APPLY_SCISSOR:
            if (payload_size != 20)
                return invalid_batch_record(opcode, offset, "bad scissor payload");
            break;
        case NKGPU_COMMAND_APPLY_GRAPHICS_IMAGE:
            if (payload_size != 8)
                return invalid_batch_record(opcode, offset, "bad graphics-image payload");
            if (!retain_batch_graphics_image(batch, read_u32(payload), read_u32(payload + 4)))
                return invalid_batch_record(opcode, offset, "unusable graphics image");
            break;
        case NKGPU_COMMAND_APPLY_VIEWPORT:
            if (payload_size != 16)
                return invalid_batch_record(opcode, offset, "bad viewport payload");
            break;
        case NKGPU_COMMAND_DRAW:
            if (payload_size != 12)
                return invalid_batch_record(opcode, offset, "bad draw payload");
            break;
        case NKGPU_COMMAND_DRAW_EX:
            if (payload_size != 20)
                return invalid_batch_record(opcode, offset, "bad draw-ex payload");
            break;
        case NKGPU_COMMAND_DISPATCH:
            if (payload_size != 12)
                return invalid_batch_record(opcode, offset, "bad dispatch payload");
            break;
        case NKGPU_COMMAND_COPY_BUFFER:
            if (payload_size != 20)
                return invalid_batch_record(opcode, offset, "bad buffer-copy payload");
            {
                nkgpu_buffer_copy_desc desc{};
                desc.struct_size = sizeof(desc);
                desc.source = nkgpu_buffer{read_u32(payload)};
                desc.source_offset = read_u32(payload + 4);
                desc.destination = nkgpu_buffer{read_u32(payload + 8)};
                desc.destination_offset = read_u32(payload + 12);
                desc.size = read_u32(payload + 16);
                auto *source = buffer_pool.get_retained(desc.source);
                auto *destination = buffer_pool.get_retained(desc.destination);
                if (!source || !destination || source->value.owner != batch.owner ||
                    destination->value.owner != batch.owner ||
                    validate_buffer_copy(desc, source->value, destination->value) != NKGPU_OK)
                    return invalid_batch_record(opcode, offset, "invalid buffer-copy range");
                if (!retain_batch_resource(batch, BufferKind, desc.source) ||
                    !retain_batch_resource(batch, BufferKind, desc.destination))
                    return invalid_batch_record(opcode, offset, "unusable buffer-copy handle");
            }
            break;
        case NKGPU_COMMAND_COPY_IMAGE:
            if (payload_size != 48)
                return invalid_batch_record(opcode, offset, "bad image-copy payload");
            {
                nkgpu_image_copy_desc desc{};
                desc.struct_size = sizeof(desc);
                desc.source = nkgpu_image{read_u32(payload)};
                desc.source_mip = read_u32(payload + 4);
                desc.source_layer = read_u32(payload + 8);
                desc.source_x = read_u32(payload + 12);
                desc.source_y = read_u32(payload + 16);
                desc.destination = nkgpu_image{read_u32(payload + 20)};
                desc.destination_mip = read_u32(payload + 24);
                desc.destination_layer = read_u32(payload + 28);
                desc.destination_x = read_u32(payload + 32);
                desc.destination_y = read_u32(payload + 36);
                desc.width = read_u32(payload + 40);
                desc.height = read_u32(payload + 44);
                auto *source = image_pool.get_retained(desc.source);
                auto *destination = image_pool.get_retained(desc.destination);
                if (!source || !destination || source->value.owner != batch.owner ||
                    destination->value.owner != batch.owner ||
                    validate_image_copy(desc, source->value, destination->value) != NKGPU_OK)
                    return invalid_batch_record(opcode, offset, "invalid image-copy region");
                if (!retain_batch_resource(batch, ImageKind, desc.source) ||
                    !retain_batch_resource(batch, ImageKind, desc.destination))
                    return invalid_batch_record(opcode, offset, "unusable image-copy handle");
            }
            break;
        case NKGPU_COMMAND_COPY_BUFFER_TO_IMAGE:
        case NKGPU_COMMAND_COPY_IMAGE_TO_BUFFER:
            if (payload_size != 40)
                return invalid_batch_record(opcode, offset, "bad buffer-image payload");
            {
                nkgpu_buffer_image_copy_desc desc{};
                desc.struct_size = sizeof(desc);
                desc.buffer = nkgpu_buffer{read_u32(payload)};
                desc.buffer_offset = read_u32(payload + 4);
                desc.row_pitch = read_u32(payload + 8);
                desc.image = nkgpu_image{read_u32(payload + 12)};
                desc.mip_level = read_u32(payload + 16);
                desc.layer = read_u32(payload + 20);
                desc.x = read_u32(payload + 24);
                desc.y = read_u32(payload + 28);
                desc.width = read_u32(payload + 32);
                desc.height = read_u32(payload + 36);
                auto *buffer = buffer_pool.get_retained(desc.buffer);
                auto *image = image_pool.get_retained(desc.image);
                uint32_t row_pitch = 0;
                if (!buffer || !image || buffer->value.owner != batch.owner ||
                    image->value.owner != batch.owner ||
                    validate_buffer_image_copy(desc, buffer->value, image->value, row_pitch) !=
                        NKGPU_OK)
                    return invalid_batch_record(opcode, offset, "invalid buffer-image range");
                if (!retain_batch_resource(batch, BufferKind, desc.buffer) ||
                    !retain_batch_resource(batch, ImageKind, desc.image))
                    return invalid_batch_record(opcode, offset, "unusable buffer-image handle");
            }
            break;
        default:
            return invalid_batch_record(opcode, offset, "unknown opcode");
        }
        offset += record_size;
    }
    return offset == size;
}

/* Resolves the backend availability a deferred destroy would need, once. */
static bool batch_backend_available(Handle owner) {
    bool available = false;
    if (prepare_resource_destroy(owner, available) != NKGPU_OK)
        return false;
    return available;
}

/* Releases every pin recorded from `from` onward. */
static void release_batch_retention(Batch &batch, size_t from) {
    bool backend_available = false;
    bool availability_known = false;
    while (batch.retained.size() > from) {
        const RetainedResource retained = batch.retained.back();
        batch.retained.pop_back();
        if (!availability_known) {
            backend_available = batch_backend_available(batch.owner);
            availability_known = true;
        }
        unpin_resource(retained.kind, retained.slot, backend_available);
    }
}

/*
 * Retired slots stay hidden from the registry so their owner's handle is
 * invalid, but the shared interpreter resolves handles through it during
 * replay. Re-activating a retired slot for the duration of a submission keeps
 * one implementation of command replay instead of two.
 */
static void set_retained_active(uint32_t kind, uint32_t slot_index, bool active) {
    if (!slot_index)
        return;
    switch (kind) {
    case SamplerKind:
        if (slot_index <= sampler_pool.slots.size()) {
            auto &s = sampler_pool.slots[slot_index - 1];
            if (s.retired)
                s.active = active;
        }
        break;
    case ImageKind:
        if (slot_index <= image_pool.slots.size()) {
            auto &s = image_pool.slots[slot_index - 1];
            if (s.retired)
                s.active = active;
        }
        break;
    case PipelineKind:
        if (slot_index <= pipeline_pool.slots.size()) {
            auto &s = pipeline_pool.slots[slot_index - 1];
            if (s.retired)
                s.active = active;
        }
        break;
    case ShaderKind:
        if (slot_index <= shader_pool.slots.size()) {
            auto &s = shader_pool.slots[slot_index - 1];
            if (s.retired)
                s.active = active;
        }
        break;
    case BufferKind:
        if (slot_index <= buffer_pool.slots.size()) {
            auto &s = buffer_pool.slots[slot_index - 1];
            if (s.retired)
                s.active = active;
        }
        break;
    default:
        break;
    }
}

nkgpu_result nkgpu_batch_begin(nkgpu_renderer renderer, nkgpu_batch *out_batch) {
    std::lock_guard batch_lock(batch_submission_mutex);
    if (!out_batch)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid batch output");
    *out_batch = 0;
    auto *slot = renderer_pool.get(renderer);
    if (!slot)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (slot->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    Batch batch{};
    batch.owner = renderer;
    const Handle handle = batch_pool.add(batch);
    if (!handle)
        return fail(NKGPU_ERROR_OUT_OF_MEMORY, "batch pool full");
    *out_batch = handle;
    return NKGPU_OK;
}

static bool retain_batch_render_pass(Batch &batch, const nkgpu_render_pass_desc &desc) {
    if (desc.struct_size < sizeof(nkgpu_render_pass_desc) ||
        desc.color_count > NKGPU_MAX_COLOR_ATTACHMENTS) {
        fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid batch render-pass descriptor");
        return false;
    }

    uint32_t pass_width = 0;
    uint32_t pass_height = 0;
    uint32_t pass_sample_count = 1;
    for (uint32_t index = 0; index < desc.color_count; ++index) {
        const nkgpu_color_attachment &attachment = desc.colors[index];
        auto *color = image_pool.get_retained(attachment.image);
        if (!color || color->value.owner != batch.owner || !color->value.color_attachment.id ||
            !(color->value.usage & NKGPU_IMAGE_RENDER_TARGET) ||
            !valid_attachment_action(attachment.action)) {
            fail(NKGPU_ERROR_INVALID_HANDLE, "invalid batch render-pass color attachment");
            return false;
        }
        if (!pass_width) {
            pass_width = color->value.width;
            pass_height = color->value.height;
            pass_sample_count = color->value.sample_count;
        }
        if (color->value.width != pass_width || color->value.height != pass_height ||
            color->value.sample_count != pass_sample_count) {
            fail(NKGPU_ERROR_INVALID_ARGUMENT,
                 "batch render-pass attachments have mismatched extents");
            return false;
        }
        if (attachment.resolve_image.id) {
            auto *resolve = image_pool.get_retained(attachment.resolve_image);
            if (!resolve || resolve->value.owner != batch.owner ||
                !resolve->value.resolve_attachment.id ||
                !(resolve->value.usage & NKGPU_IMAGE_RENDER_TARGET)) {
                fail(NKGPU_ERROR_INVALID_HANDLE, "invalid batch render-pass resolve image");
                return false;
            }
            if (resolve->value.format != color->value.format ||
                resolve->value.width != color->value.width ||
                resolve->value.height != color->value.height || resolve->value.sample_count != 1 ||
                color->value.sample_count <= 1) {
                fail(NKGPU_ERROR_INVALID_ARGUMENT,
                     "batch render-pass resolve image is incompatible");
                return false;
            }
        }
    }
    if (desc.depth_stencil.id) {
        auto *depth = image_pool.get_retained(desc.depth_stencil);
        if (!depth || depth->value.owner != batch.owner || !depth->value.depth_attachment.id ||
            !(depth->value.usage & NKGPU_IMAGE_DEPTH_STENCIL) ||
            !valid_attachment_action(desc.depth_stencil_action)) {
            fail(NKGPU_ERROR_INVALID_HANDLE, "invalid batch render-pass depth attachment");
            return false;
        }
        if (!pass_width) {
            pass_width = depth->value.width;
            pass_height = depth->value.height;
            pass_sample_count = depth->value.sample_count;
        }
        if (depth->value.width != pass_width || depth->value.height != pass_height ||
            depth->value.sample_count != pass_sample_count) {
            fail(NKGPU_ERROR_INVALID_ARGUMENT,
                 "batch render-pass depth extent does not match colors");
            return false;
        }
    }
    if (!pass_width || !pass_height) {
        fail(NKGPU_ERROR_INVALID_ARGUMENT, "batch render pass has no attachments");
        return false;
    }

    for (uint32_t index = 0; index < desc.color_count; ++index) {
        if (!retain_batch_resource(batch, ImageKind, desc.colors[index].image) ||
            (desc.colors[index].resolve_image.id &&
             !retain_batch_resource(batch, ImageKind, desc.colors[index].resolve_image))) {
            fail(NKGPU_ERROR_INVALID_HANDLE, "batch render-pass image cannot be retained");
            return false;
        }
    }
    if (desc.depth_stencil.id && !retain_batch_resource(batch, ImageKind, desc.depth_stencil)) {
        fail(NKGPU_ERROR_INVALID_HANDLE, "batch render-pass depth image cannot be retained");
        return false;
    }
    return true;
}

nkgpu_result nkgpu_batch_append_pass(nkgpu_batch batch, const nkgpu_batch_pass *pass) {
    std::lock_guard lock(batch_submission_mutex);
    auto *slot = batch_pool.get(batch);
    if (!slot || slot->value.client_released)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale batch");
    if (slot->value.sealed)
        return fail(NKGPU_ERROR_WRONG_STATE, "batch is sealed");
    if (!pass || pass->struct_size < offsetof(nkgpu_batch_pass, render_pass))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid batch pass");
    if (pass->kind != NKGPU_BATCH_PASS_WINDOW && pass->kind != NKGPU_BATCH_PASS_COMPUTE &&
        pass->kind != NKGPU_BATCH_PASS_COPY && pass->kind != NKGPU_BATCH_PASS_RENDER)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid batch pass kind");
    if (pass->kind != NKGPU_BATCH_PASS_RENDER && pass->clear > 1)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid batch pass clear flag");
    if (pass->kind == NKGPU_BATCH_PASS_RENDER &&
        (pass->struct_size < sizeof(nkgpu_batch_pass) || !pass->render_pass))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "batch render pass descriptor is too small");
    BatchPass recorded{};
    recorded.kind = pass->kind;
    recorded.clear = pass->clear;
    if (pass->kind == NKGPU_BATCH_PASS_WINDOW) {
        if (!pass->width || !pass->height || pass->width > INT32_MAX || pass->height > INT32_MAX)
            return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid batch window-pass extent");
        recorded.width = pass->width;
        recorded.height = pass->height;
    } else if (pass->kind == NKGPU_BATCH_PASS_RENDER) {
        const size_t before = slot->value.retained.size();
        if (!retain_batch_render_pass(slot->value, *pass->render_pass)) {
            release_batch_retention(slot->value, before);
            return static_cast<nkgpu_result>(NKGPU_ERROR_INVALID_ARGUMENT);
        }
        recorded.render_pass = *pass->render_pass;
    }
    slot->value.passes.push_back(std::move(recorded));
    return NKGPU_OK;
}

nkgpu_result nkgpu_batch_append_render_pass(nkgpu_batch batch, const nkgpu_render_pass_desc *desc) {
    if (!desc)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "batch render-pass descriptor is null");
    nkgpu_batch_pass pass{};
    pass.struct_size = sizeof(pass);
    pass.kind = NKGPU_BATCH_PASS_RENDER;
    pass.render_pass = desc;
    return nkgpu_batch_append_pass(batch, &pass);
}

nkgpu_result nkgpu_batch_append_command(nkgpu_batch batch, const uint8_t *commands, uint32_t size) {
    std::lock_guard lock(batch_submission_mutex);
    auto *slot = batch_pool.get(batch);
    if (!slot || slot->value.client_released)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale batch");
    if (slot->value.sealed)
        return fail(NKGPU_ERROR_WRONG_STATE, "batch is sealed");
    if (!commands || !size)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "empty command stream");
    if (slot->value.passes.empty())
        return fail(NKGPU_ERROR_WRONG_STATE, "append a pass before its commands");
    const size_t before = slot->value.retained.size();
    const size_t images_before = slot->value.retained_images.size();
    if (!retain_batch_records(slot->value, commands, size)) {
        /* Roll back any pins taken before the invalid record. */
        release_batch_retention(slot->value, before);
        release_batch_images(slot->value, images_before);
        /* Keep the specific reason from the failing record. */
        const std::string detail = nkgpu_last_error();
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid batch command stream: %s",
                    detail.c_str());
    }
    auto &pass = slot->value.passes.back();
    pass.commands.insert(pass.commands.end(), commands, commands + size);
    return NKGPU_OK;
}

nkgpu_result nkgpu_batch_append_command_stream(nkgpu_batch batch,
                                               const nkgpu_command_stream_desc *desc) {
    if (!desc || desc->struct_size < sizeof(nkgpu_command_stream_desc))
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid command stream descriptor");
    if (desc->version != NKGPU_COMMAND_STREAM_VERSION_1)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "unsupported command stream version %u",
                    desc->version);
    return nkgpu_batch_append_command(batch, desc->commands, desc->size);
}

nkgpu_result nkgpu_batch_seal(nkgpu_batch batch) {
    std::lock_guard lock(batch_submission_mutex);
    auto *slot = batch_pool.get(batch);
    if (!slot || slot->value.client_released)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale batch");
    if (slot->value.sealed)
        return NKGPU_OK;
    if (slot->value.passes.empty())
        return fail(NKGPU_ERROR_WRONG_STATE, "batch has no passes");
    slot->value.sealed = true;
    return NKGPU_OK;
}

static nkgpu_result submit_batch(nkgpu_renderer renderer, nkgpu_batch batch,
                                 const nk_surface_frame_target *frame_target, bool retained) {
    std::lock_guard batch_lock(batch_submission_mutex);
    auto *rs = renderer_pool.get(renderer);
    auto *bs = batch_pool.get(batch);
    if (!rs || !bs || (!retained && bs->value.client_released))
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer or batch");
    if (rs->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    /*
     * Submission is render-executor work: acquisition and presentation stay with
     * the platform executor, so a batch never owns a surface.
     */
    if (!nk_executor_is_current(NK_EXECUTOR_RENDER))
        return fail(NKGPU_ERROR_WRONG_THREAD, "batch submission requires the render executor");
    if (bs->value.owner != renderer)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "batch belongs to another renderer");
    if (!bs->value.sealed)
        return fail(NKGPU_ERROR_WRONG_STATE, "batch is not sealed");
    if (bs->value.passes.empty())
        return fail(NKGPU_ERROR_WRONG_STATE, "batch has no passes");
    if (frame_target) {
        if (!target_context_matches_renderer(rs->value, *frame_target)) {
            ++rs->value.surface_recreations;
            mark_renderer_lost(renderer, rs->value);
            return fail(NKGPU_ERROR_DEVICE_LOST,
                        "surface graphics context changed; recreate the GPU renderer");
        }
        const nkgpu_result bound = nkgpu_bind_frame_target(frame_target);
        if (bound != NKGPU_OK) {
            if (bound == NKGPU_ERROR_DEVICE_LOST && !surface_loss_preserves_context(rs->value))
                mark_renderer_lost(renderer, rs->value);
            return bound;
        }
    }
    /* Reject an impossible submission before any GPU state changes. */
    if (rs->value.state != RendererState::Ready || active_renderer)
        return fail(NKGPU_ERROR_WRONG_STATE, "a renderer frame is already active");
    for (const auto &retained : bs->value.retained)
        set_retained_active(retained.kind, retained.slot, true);

    nkgpu_result result = frame_target ? begin_frame_with_target(renderer, *frame_target)
                                       : nkgpu_frame_begin(renderer);
    size_t index = 0;
    while (result == NKGPU_OK && index < bs->value.passes.size()) {
        const BatchPass &pass = bs->value.passes[index];
        if (pass.kind == NKGPU_BATCH_PASS_WINDOW)
            result = nkgpu_begin_window_pass(renderer, pass.width, pass.height, pass.clear);
        else if (pass.kind == NKGPU_BATCH_PASS_RENDER)
            result = nkgpu_begin_render_pass(renderer, &pass.render_pass);
        else if (pass.kind == NKGPU_BATCH_PASS_COMPUTE)
            result = nkgpu_begin_compute_pass(renderer);
        else
            result = nkgpu_begin_copy_pass(renderer);
        if (result != NKGPU_OK)
            break;
        if (!pass.commands.empty())
            result = nkgpu_submit_commands(renderer, pass.commands.data(),
                                           static_cast<uint32_t>(pass.commands.size()));
        const nkgpu_result ended = nkgpu_end_pass(renderer);
        if (result == NKGPU_OK)
            result = ended;
        ++index;
    }
    if (active_renderer == renderer) {
        /* Presentation stays with the surface owner, so the frame is not presented. */
        const nkgpu_result committed = nkgpu_end_frame_deferred_present(renderer);
        if (result == NKGPU_OK)
            result = committed;
    }

    for (const auto &retained : bs->value.retained)
        set_retained_active(retained.kind, retained.slot, false);
    return result;
}

nkgpu_result nkgpu_bind_frame_target(const nk_surface_frame_target *frame_target) {
    if (!frame_target || frame_target->struct_size < sizeof(nk_surface_frame_target) ||
        frame_target->api == 0 || !frame_target->device.id || frame_target->width <= 0 ||
        frame_target->height <= 0)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "invalid acquired frame target");
    if (!nk_executor_is_current(NK_EXECUTOR_RENDER))
        return fail(NKGPU_ERROR_WRONG_THREAD, "frame-target binding requires the render executor");
    bool ticket_bound = false;
    if (frame_target->frame != NK_INVALID_HANDLE) {
        nk::core::FrameTicket ticket{};
        if (!nk::core::lookup_frame_ticket(frame_target->frame, &ticket))
            return fail(NKGPU_ERROR_INVALID_HANDLE, "render frame ticket is unavailable");
        if (!ticket.backend.bind)
            return fail(NKGPU_ERROR_UNKNOWN, "render frame ticket has no bind operation");
        const nk_result bound = ticket.backend.bind(ticket);
        if (bound != NK_OK) {
            if (bound == NK_ERROR_SURFACE_LOST)
                nk::core::mark_frame_surface_lost(ticket.frame);
            return fail(bound == NK_ERROR_SURFACE_LOST ? NKGPU_ERROR_DEVICE_LOST
                                                       : NKGPU_ERROR_UNKNOWN,
                        "frame-target binding: %s", nk_last_error());
        }
        ticket_bound = true;
    }
    /* Explicit APIs carry all state needed by Sokol in the immutable target.
       Their immediate context/command queue is intentionally render-owned, so
       binding is validation rather than a second surface lookup. */
    if (frame_target->api == NK_GRAPHICS_D3D11 || frame_target->api == NK_GRAPHICS_METAL) {
        if (!frame_target->native_device || !frame_target->native_context)
            return fail(NKGPU_ERROR_INVALID_ARGUMENT,
                        "explicit frame target is missing its device binding");
        return NKGPU_OK;
    }
    /* GTK/Web remain aliased during the GL migration. Physical GL/EGL backends
       bind their retained context and drawable without querying the surface. */
    if (nk::core::render_executor_physical() && !ticket_bound) {
        const nk_result bound = nk_graphics_bind_frame_target(frame_target);
        if (bound != NK_OK)
            return fail(bound == NK_ERROR_SURFACE_LOST ? NKGPU_ERROR_DEVICE_LOST
                                                       : NKGPU_ERROR_UNKNOWN,
                        "frame-target binding: %s", nk_last_error());
    }
    return NKGPU_OK;
}

nkgpu_result nkgpu_batch_submit(nkgpu_renderer renderer, nkgpu_batch batch,
                                const nk_surface_frame_target *frame_target) {
    return submit_batch(renderer, batch, frame_target, false);
}

static void release_batch_if_unused(nkgpu_batch batch) {
    if (auto *slot = batch_pool.get(batch);
        slot && slot->value.client_released && !slot->value.frame_steps) {
        release_batch_retention(slot->value, 0);
        release_batch_images(slot->value, 0);
        batch_pool.remove(*slot);
    }
}

nkgpu_result nkgpu_batch_destroy(nkgpu_batch batch) {
    std::lock_guard batch_lock(batch_submission_mutex);
    auto *slot = batch_pool.get(batch);
    if (!slot || slot->value.client_released)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale batch");
    slot->value.client_released = true;
    release_batch_if_unused(batch);
    return NKGPU_OK;
}

struct GpuFrameStep {
    nkgpu_renderer renderer;
    nkgpu_batch batch;
    nk_surface surface;
    bool retained = false;

    ~GpuFrameStep() {
        if (!retained)
            return;
        std::lock_guard lock(batch_submission_mutex);
        if (auto *slot = batch_pool.get(batch))
            --slot->value.frame_steps;
        release_batch_if_unused(batch);
    }
};

nkgpu_result nkgpu_frame_step_batch(nkgpu_renderer renderer, nkgpu_batch batch,
                                    nk_surface_frame_step *out_step) {
    if (!nk_executor_is_current(NK_EXECUTOR_PLATFORM))
        return fail(NKGPU_ERROR_WRONG_THREAD, "frame step requires the platform executor");
    if (!out_step)
        return fail(NKGPU_ERROR_INVALID_ARGUMENT, "frame step output is null");
    auto step = std::make_shared<GpuFrameStep>();
    {
        std::lock_guard lock(batch_submission_mutex);
        const auto *owner = renderer_pool.get(renderer);
        auto *batch_slot = batch_pool.get(batch);
        if (!owner || !batch_slot || batch_slot->value.client_released ||
            batch_slot->value.owner != renderer)
            return fail(NKGPU_ERROR_INVALID_HANDLE, "invalid frame step renderer or batch");
        if (!batch_slot->value.sealed)
            return fail(NKGPU_ERROR_WRONG_STATE, "frame step requires a sealed batch");
        step->renderer = renderer;
        step->batch = batch;
        step->surface = owner->value.surface;
        ++batch_slot->value.frame_steps;
        step->retained = true;
    }
    const auto execute = [](void *data, const nk::core::FrameTicket &ticket) -> nk_result {
        const auto &gpu = *static_cast<const GpuFrameStep *>(data);
        if (gpu.surface != ticket.surface)
            return NK_ERROR_INVALID_ARGUMENT;
        const nkgpu_result submitted = submit_batch(gpu.renderer, gpu.batch, &ticket.target, true);
        if (submitted == NKGPU_OK)
            return NK_OK;
        return submitted == NKGPU_ERROR_DEVICE_LOST ? NK_ERROR_SURFACE_LOST : NK_ERROR_UNKNOWN;
    };
    const auto result = nk::core::register_frame_step({std::move(step), execute}, out_step);
    return result == NK_OK ? NKGPU_OK
                           : fail(NKGPU_ERROR_UNKNOWN, "could not register GPU frame step");
}

nkgpu_result nkgpu_frame_abort(nkgpu_renderer r) {
    auto *rs = renderer_pool.get(r);
    if (!rs)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    const nkgpu_result access = require_streaming_resource_access(r);
    if (access != NKGPU_OK)
        return access;
    const nkgpu_result activated = activate_renderer(r);
    if (activated != NKGPU_OK)
        return activated;
    if (rs->value.in_pass && rs->value.copy_pass && rs->value.api->transfer &&
        rs->value.api->transfer->end_pass && !rs->value.api->transfer->end_pass())
        return fail(NKGPU_ERROR_UNKNOWN, "transfer pass could not be discarded");
    if (rs->value.in_pass && !rs->value.copy_pass)
        sg_end_pass();
    end_frame_timing(rs->value);
    sg_commit();
    close_frame_autorelease_pool();
    rs->value.state = RendererState::Ready;
    rs->value.in_pass = false;
    rs->value.compute_pass = false;
    rs->value.copy_pass = false;
    rs->value.pass_width = 0;
    rs->value.pass_height = 0;
    rs->value.has_frame_target = false;
    rs->value.frame_target = {};
    rs->value.bindings = {};
    active_renderer = 0;
    return NKGPU_OK;
}

static nkgpu_result end_frame(nkgpu_renderer r, bool present_surface) {
    auto *rs = renderer_pool.get(r);
    if (!rs)
        return fail(NKGPU_ERROR_INVALID_HANDLE, "stale renderer");
    if (rs->value.state == RendererState::Lost)
        return fail(NKGPU_ERROR_DEVICE_LOST, "renderer device is lost");
    if (rs->value.state != RendererState::FrameActive || active_renderer != r)
        return fail(NKGPU_ERROR_WRONG_STATE, "no active frame");
    if (present_surface && rs->value.frame_target.frame != NK_INVALID_HANDLE)
        return fail(NKGPU_ERROR_WRONG_STATE, "acquired frames must be presented by their owner");
    const bool had_frame_target = rs->value.has_frame_target;
    const nkgpu_result activated = activate_renderer(r);
    if (activated != NKGPU_OK)
        return activated;
    if (rs->value.in_pass && rs->value.copy_pass && rs->value.api->transfer &&
        rs->value.api->transfer->end_pass && !rs->value.api->transfer->end_pass())
        return fail(NKGPU_ERROR_UNKNOWN, "transfer pass could not be completed");
    if (rs->value.in_pass && !rs->value.copy_pass)
        sg_end_pass();
    end_frame_timing(rs->value);
    sg_commit();
    close_frame_autorelease_pool();
    nkgpu_result submit_result = NKGPU_OK;
    if (!present_surface && rs->value.frame_target.frame != NK_INVALID_HANDLE) {
        nk_result submitted = NK_OK;
        nk::core::FrameTicket ticket{};
        if (!nk::core::lookup_frame_ticket(rs->value.frame_target.frame, &ticket)) {
            submit_result = fail(NKGPU_ERROR_INVALID_HANDLE, "render frame ticket is unavailable");
        } else if (!ticket.backend.submit) {
            submit_result =
                fail(NKGPU_ERROR_UNKNOWN, "render frame ticket has no submit operation");
        } else {
            submitted = ticket.backend.submit(ticket);
            if (submitted == NK_OK) {
                nk::core::mark_frame_render_submitted(ticket.frame);
            } else {
                if (submitted == NK_ERROR_SURFACE_LOST)
                    nk::core::mark_frame_surface_lost(ticket.frame);
                submit_result = fail(submitted == NK_ERROR_SURFACE_LOST ? NKGPU_ERROR_DEVICE_LOST
                                                                        : NKGPU_ERROR_UNKNOWN,
                                     "render submit: %s", nk_last_error());
            }
        }
    }
    rs->value.state = RendererState::Ready;
    rs->value.in_pass = false;
    rs->value.compute_pass = false;
    rs->value.copy_pass = false;
    rs->value.pass_width = 0;
    rs->value.pass_height = 0;
    rs->value.has_frame_target = false;
    rs->value.frame_target = {};
    active_renderer = 0;
    if (submit_result != NKGPU_OK) {
        if (submit_result == NKGPU_ERROR_DEVICE_LOST && !surface_loss_preserves_context(rs->value))
            mark_renderer_lost(r, rs->value);
        return submit_result;
    }
    nk_result present_result = NK_OK;
    if (present_surface && had_frame_target && !rs->value.headless) {
#if defined(NKGPU_TESTING)
        present_result =
            fail_next_present ? NK_ERROR_UNKNOWN : nk_surface_present(rs->value.surface);
#else
        present_result = nk_surface_present(rs->value.surface);
#endif
    }
#if defined(NKGPU_TESTING)
    if (present_surface && had_frame_target && fail_next_present) {
        fail_next_present = false;
        mark_renderer_lost(r, rs->value);
        return fail(NKGPU_ERROR_DEVICE_LOST, "injected present failure");
    }
#endif
    if (present_result != NK_OK) {
        if (present_result == NK_ERROR_SURFACE_LOST && !surface_loss_preserves_context(rs->value))
            mark_renderer_lost(r, rs->value);
        return fail(present_result == NK_ERROR_SURFACE_LOST ? NKGPU_ERROR_DEVICE_LOST
                                                            : NKGPU_ERROR_UNKNOWN,
                    "present: %s", nk_last_error());
    }
    ++rs->value.frames;
#if defined(NKGPU_TESTING)
    if (rs->value.test_frames_before_loss != UINT64_MAX) {
        if (rs->value.test_frames_before_loss)
            --rs->value.test_frames_before_loss;
        if (!rs->value.test_frames_before_loss)
            mark_renderer_lost(r, rs->value);
    }
#endif
    return NKGPU_OK;
}

nkgpu_result nkgpu_end_frame(nkgpu_renderer r) {
    return end_frame(r, true);
}

nkgpu_result nkgpu_end_frame_deferred_present(nkgpu_renderer r) {
    return end_frame(r, false);
}
}
