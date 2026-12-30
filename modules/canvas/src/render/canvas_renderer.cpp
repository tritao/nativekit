// UI renderer: construction, device objects and pipelines, custom effect registration, frames and
// stats.

#include "canvas_renderer_internal.h"
#include "canvas_shader_tables.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace nkcanvas {

using namespace canvas_renderer_detail;

namespace {

template <typename Table>
bool create_shader(CanvasRendererImpl::State &state, const Table &table, nkgpu_shader &out_shader) {
    return gpu_result(state, nkgpu_shader_create_from_table(state.renderer, table, std::size(table),
                                                            &out_shader));
}

struct VertexAttribute {
    uint32_t location;
    uint32_t offset;
    nkgpu_vertex_format format;
};

struct PipelineOptions {
    const nkgpu_blend_state *blend = nullptr;
    const nkgpu_stencil_state *stencil = nullptr;
    bool depth_stencil = false;
    bool cull = false;
    nkgpu_cull_mode cull_mode = NKGPU_CULLMODE_NONE;
    nkgpu_face_winding winding = NKGPU_FACEWINDING_CCW;
    bool set_color_mask = false;
    nkgpu_color_write_mask color_mask = NKGPU_COLORMASK_RGBA;
    /* One element of its buffer per instance of a unit quad drawn without indices (ui_quad). */
    bool instanced = false;
};

bool create_pipeline(CanvasRendererImpl::State &state, nkgpu_shader shader, uint32_t stride,
                     std::span<const VertexAttribute> attributes, const PipelineOptions &options,
                     nkgpu_pipeline &out_pipeline) {
    nkgpu_pipeline_builder builder{};
    if (!gpu_result(state, nkgpu_pipeline_begin(state.renderer, shader, stride, &builder)))
        return false;
    for (const auto &attribute : attributes) {
        if (!gpu_result(state, nkgpu_pipeline_attribute(builder, attribute.location, 0,
                                                        attribute.offset, attribute.format)))
            return false;
    }
    if ((options.instanced &&
         !gpu_result(state, nkgpu_pipeline_vertex_buffer(builder, 0, stride,
                                                         NKGPU_VERTEXSTEP_PER_INSTANCE, 1))) ||
        !gpu_result(state, nkgpu_pipeline_index_type(builder, options.instanced
                                                                  ? NKGPU_INDEXTYPE_NONE
                                                                  : NKGPU_INDEXTYPE_UINT32)) ||
        (options.blend && !gpu_result(state, nkgpu_pipeline_blend(builder, options.blend))) ||
        (options.stencil && !gpu_result(state, nkgpu_pipeline_stencil(builder, options.stencil))) ||
        (options.depth_stencil && !gpu_result(state, nkgpu_pipeline_depth_stencil(builder, 1))) ||
        (options.cull && !gpu_result(state, nkgpu_pipeline_cull_mode(builder, options.cull_mode,
                                                                     options.winding))) ||
        (options.set_color_mask &&
         !gpu_result(state, nkgpu_pipeline_color_write_mask(builder, options.color_mask))))
        return false;
    return gpu_result(state, nkgpu_pipeline_end(builder, &out_pipeline));
}

bool create_pipeline(CanvasRendererImpl::State &state, nkgpu_shader shader, uint32_t stride,
                     std::initializer_list<VertexAttribute> attributes,
                     const PipelineOptions &options, nkgpu_pipeline &out_pipeline) {
    return create_pipeline(state, shader, stride, std::span{attributes}, options, out_pipeline);
}

nkgpu_blend_state premultiplied_blend() {
    return {1,
            NKGPU_BLENDFACTOR_ONE,
            NKGPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            NKGPU_BLENDOP_ADD,
            NKGPU_BLENDFACTOR_ONE,
            NKGPU_BLENDFACTOR_ONE_MINUS_SRC_ALPHA,
            NKGPU_BLENDOP_ADD};
}

const char *custom_fragment_source(nkgpu_backend backend,
                                   const CustomEffectRegistration &registration) {
    if (backend == NKGPU_BACKEND_D3D11)
        return registration.hlsl5_fragment;
    if (backend == NKGPU_BACKEND_METAL)
        return registration.metal_macos_fragment;
    return backend == NKGPU_BACKEND_GLES3 ? registration.glsl300es_fragment
                                          : registration.glsl410_fragment;
}

bool create_custom_effect(CanvasRendererImpl::State &state,
                          const CustomEffectRegistration &registration, nkgpu_shader &out_shader,
                          nkgpu_pipeline &out_pipeline) {
    if (!registration.registration_id || !registration.name || !registration.name[0] ||
        registration.parameter_components > kCustomEffectParameterComponents ||
        registration.pass_count != 1 || registration.sampling_inputs != 1)
        return fail(state, "invalid custom effect registration");
    for (const float value : registration.ink_overflow)
        if (!std::isfinite(value) || value < 0.0f)
            return fail(state, "invalid custom effect ink overflow");
    const nkgpu_backend backend = nkgpu_query_backend(state.renderer);
    const char *fragment = custom_fragment_source(backend, registration);
    if (!fragment)
        return fail(state, "custom effect shader source is unavailable for this backend");
    auto standard = std::to_array(shader_source::effect_default_table);
    for (auto &entry : standard)
        entry.fragment = fragment;
    if (!gpu_result(state, nkgpu_shader_create_from_table(state.renderer, standard.data(),
                                                          standard.size(), &out_shader)))
        return false;
    const auto blend = premultiplied_blend();
    PipelineOptions options{};
    options.blend = &blend;
    return create_pipeline(
        state, out_shader, sizeof(TextureVertex),
        {{0, 0, NKGPU_VERTEXFORMAT_FLOAT2}, {1, sizeof(float) * 2, NKGPU_VERTEXFORMAT_FLOAT2}},
        options, out_pipeline);
}

nkgpu_stencil_face_state stencil_face(nkgpu_compare_func compare, nkgpu_stencil_op fail_op,
                                      nkgpu_stencil_op depth_fail_op, nkgpu_stencil_op pass_op) {
    return {compare, fail_op, depth_fail_op, pass_op};
}

} // namespace

namespace canvas_renderer_detail {

template <typename Table>
static bool ensure_texture_pipeline(CanvasRendererImpl::State &state, const Table &table,
                                    nkgpu_shader &shader, nkgpu_pipeline &pipeline) {
    if (pipeline.id)
        return true;
    if (!shader.id && !create_shader(state, table, shader))
        return false;
    const auto premultiplied = premultiplied_blend();
    PipelineOptions color_options{};
    color_options.blend = &premultiplied;
    return create_pipeline(state, shader, sizeof(TextureVertex),
                           {{0, offsetof(TextureVertex, x), NKGPU_VERTEXFORMAT_FLOAT2},
                            {1, offsetof(TextureVertex, u), NKGPU_VERTEXFORMAT_FLOAT2}},
                           color_options, pipeline);
}

bool ensure_composite_pipeline(CanvasRendererImpl::State &state) {
    return ensure_texture_pipeline(state, shader_source::composite_default_table,
                                   state.composite_shader, state.composite_pipeline);
}

static nkgpu_stencil_state make_stencil_state(nkgpu_stencil_face_state front,
                                              nkgpu_stencil_face_state back) {
    nkgpu_stencil_state result{};
    result.enabled = 1;
    result.read_mask = 0xFF;
    result.write_mask = 0xFF;
    result.front = front;
    result.back = back;
    return result;
}

bool ensure_clear_pipeline(CanvasRendererImpl::State &state) {
    if (state.clear_pipeline.id)
        return true;
    if (!state.solid_shader.id &&
        !create_shader(state, shader_source::solid_default_table, state.solid_shader))
        return false;
    return create_pipeline(state, state.solid_shader, sizeof(SolidVertex),
                           {{0, offsetof(SolidVertex, x), NKGPU_VERTEXFORMAT_FLOAT2}},
                           PipelineOptions{}, state.clear_pipeline);
}

bool ensure_fill_stencil_pipeline(CanvasRendererImpl::State &state, bool even_odd) {
    auto &pipeline = even_odd ? state.fill_stencil_even_odd_pipeline : state.fill_stencil_pipeline;
    if (pipeline.id)
        return true;
    if (!state.solid_shader.id &&
        !create_shader(state, shader_source::solid_default_table, state.solid_shader))
        return false;
    const auto stencil =
        even_odd ? make_stencil_state(stencil_face(NKGPU_COMPAREFUNC_ALWAYS, NKGPU_STENCILOP_KEEP,
                                                   NKGPU_STENCILOP_KEEP, NKGPU_STENCILOP_INVERT),
                                      stencil_face(NKGPU_COMPAREFUNC_ALWAYS, NKGPU_STENCILOP_KEEP,
                                                   NKGPU_STENCILOP_KEEP, NKGPU_STENCILOP_INVERT))
                 : make_stencil_state(
                       stencil_face(NKGPU_COMPAREFUNC_ALWAYS, NKGPU_STENCILOP_KEEP,
                                    NKGPU_STENCILOP_KEEP, NKGPU_STENCILOP_INCREMENT_WRAP),
                       stencil_face(NKGPU_COMPAREFUNC_ALWAYS, NKGPU_STENCILOP_KEEP,
                                    NKGPU_STENCILOP_KEEP, NKGPU_STENCILOP_DECREMENT_WRAP));
    PipelineOptions options{};
    options.stencil = &stencil;
    options.set_color_mask = true;
    options.color_mask = NKGPU_COLORMASK_NONE;
    return create_pipeline(state, state.solid_shader, sizeof(SolidVertex),
                           {{0, offsetof(SolidVertex, x), NKGPU_VERTEXFORMAT_FLOAT2}}, options,
                           pipeline);
}

static bool ensure_path_variant(CanvasRendererImpl::State &state, const PipelineOptions &options,
                                nkgpu_pipeline &pipeline) {
    if (pipeline.id)
        return true;
    if (!state.path_shader.id &&
        !create_shader(state, shader_source::path_default_table, state.path_shader))
        return false;
    return create_pipeline(state, state.path_shader, sizeof(PathVertex),
                           {{0, offsetof(PathVertex, x), NKGPU_VERTEXFORMAT_FLOAT2},
                            {1, offsetof(PathVertex, u), NKGPU_VERTEXFORMAT_FLOAT2}},
                           options, pipeline);
}

bool ensure_path_pipeline(CanvasRendererImpl::State &state) {
    if (state.path_pipeline.id)
        return true;
    const auto premultiplied = premultiplied_blend();
    PipelineOptions options{};
    options.blend = &premultiplied;
    return ensure_path_variant(state, options, state.path_pipeline);
}

bool ensure_path_cover_pipeline(CanvasRendererImpl::State &state) {
    if (state.path_cover_pipeline.id)
        return true;
    const auto premultiplied = premultiplied_blend();
    const auto zero_cover = stencil_face(NKGPU_COMPAREFUNC_NOT_EQUAL, NKGPU_STENCILOP_ZERO,
                                         NKGPU_STENCILOP_ZERO, NKGPU_STENCILOP_ZERO);
    const auto cover_stencil = make_stencil_state(zero_cover, zero_cover);
    PipelineOptions options{};
    options.blend = &premultiplied;
    options.stencil = &cover_stencil;
    return ensure_path_variant(state, options, state.path_cover_pipeline);
}

bool ensure_path_fringe_pipeline(CanvasRendererImpl::State &state) {
    if (state.path_fringe_pipeline.id)
        return true;
    const auto premultiplied = premultiplied_blend();
    const auto equal_keep = stencil_face(NKGPU_COMPAREFUNC_EQUAL, NKGPU_STENCILOP_KEEP,
                                         NKGPU_STENCILOP_KEEP, NKGPU_STENCILOP_KEEP);
    const auto fringe_stencil = make_stencil_state(equal_keep, equal_keep);
    PipelineOptions options{};
    options.blend = &premultiplied;
    options.stencil = &fringe_stencil;
    return ensure_path_variant(state, options, state.path_fringe_pipeline);
}

bool apply_effect_region_impl(CanvasRendererImpl &renderer, ResourceId source,
                              const EffectDescriptor &effect, float x, float y, float region_width,
                              float region_height);
bool apply_custom_effect_region_impl(CanvasRendererImpl &renderer, ResourceId source,
                                     const CustomEffectDescriptor &effect, float x, float y,
                                     float region_width, float region_height);
bool apply_mask_impl(CanvasRendererImpl &renderer, ResourceId source, const MaskDescriptor &mask,
                     const PreparedTexture *image);
bool draw_surface_mesh_impl(CanvasRendererImpl &renderer, const SurfaceMeshView &mesh);

static bool ensure_effect_pipeline_impl(CanvasRendererImpl::State &state) {
    return ensure_texture_pipeline(state, shader_source::effect_default_table, state.effect_shader,
                                   state.effect_pipeline);
}

static bool ensure_blur_pipeline_impl(CanvasRendererImpl::State &state) {
    return ensure_texture_pipeline(state, shader_source::blur_default_table, state.blur_shader,
                                   state.blur_pipeline);
}

static bool ensure_drop_shadow_pipeline_impl(CanvasRendererImpl::State &state) {
    return ensure_texture_pipeline(state, shader_source::drop_shadow_default_table,
                                   state.drop_shadow_shader, state.drop_shadow_pipeline);
}

static bool ensure_mask_pipeline_impl(CanvasRendererImpl::State &state) {
    return ensure_texture_pipeline(state, shader_source::mask_default_table, state.mask_shader,
                                   state.mask_pipeline);
}

static bool ensure_surface_mesh_pipeline_impl(CanvasRendererImpl::State &state) {
    if (state.surface_mesh_pipeline.id)
        return true;
    if (!state.surface_mesh_shader.id &&
        !create_shader(state, shader_source::surface_mesh_default_table, state.surface_mesh_shader))
        return false;
    PipelineOptions surface_options{};
    surface_options.depth_stencil = true;
    surface_options.cull = true;
    surface_options.cull_mode = NKGPU_CULLMODE_BACK;
    surface_options.winding = NKGPU_FACEWINDING_CCW;
    return create_pipeline(state, state.surface_mesh_shader, sizeof(SurfaceMeshVertex),
                           {{0, offsetof(SurfaceMeshVertex, x), NKGPU_VERTEXFORMAT_FLOAT3},
                            {1, offsetof(SurfaceMeshVertex, red), NKGPU_VERTEXFORMAT_UBYTE4N}},
                           surface_options, state.surface_mesh_pipeline);
}

bool ensure_effect_pipeline(CanvasRendererImpl::State &state) {
    return renderer_hooks::ensure_effect ? renderer_hooks::ensure_effect(state) : false;
}

bool ensure_blur_pipeline(CanvasRendererImpl::State &state) {
    return renderer_hooks::ensure_blur ? renderer_hooks::ensure_blur(state) : false;
}

bool ensure_drop_shadow_pipeline(CanvasRendererImpl::State &state) {
    return renderer_hooks::ensure_drop_shadow ? renderer_hooks::ensure_drop_shadow(state) : false;
}

bool ensure_mask_pipeline(CanvasRendererImpl::State &state) {
    return renderer_hooks::ensure_mask ? renderer_hooks::ensure_mask(state) : false;
}

bool ensure_surface_mesh_pipeline(CanvasRendererImpl::State &state) {
    return renderer_hooks::ensure_surface_mesh ? renderer_hooks::ensure_surface_mesh(state) : false;
}

} // namespace canvas_renderer_detail

namespace renderer_hooks {

bool (*ensure_effect)(CanvasRendererImpl::State &) = nullptr;
bool (*ensure_blur)(CanvasRendererImpl::State &) = nullptr;
bool (*ensure_drop_shadow)(CanvasRendererImpl::State &) = nullptr;
bool (*ensure_mask)(CanvasRendererImpl::State &) = nullptr;
bool (*ensure_surface_mesh)(CanvasRendererImpl::State &) = nullptr;
bool (*apply_effect_region)(CanvasRendererImpl &, ResourceId, const EffectDescriptor &, float,
                            float, float, float) = nullptr;
bool (*apply_custom_effect_region)(CanvasRendererImpl &, ResourceId, const CustomEffectDescriptor &,
                                   float, float, float, float) = nullptr;
bool (*apply_mask)(CanvasRendererImpl &, ResourceId, const MaskDescriptor &,
                   const PreparedTexture *) = nullptr;
bool (*draw_surface_mesh)(CanvasRendererImpl &, const SurfaceMeshView &) = nullptr;

} // namespace renderer_hooks

void register_display_list_renderer_hooks() {
    renderer_hooks::ensure_effect = &canvas_renderer_detail::ensure_effect_pipeline_impl;
    renderer_hooks::ensure_blur = &canvas_renderer_detail::ensure_blur_pipeline_impl;
    renderer_hooks::ensure_drop_shadow = &canvas_renderer_detail::ensure_drop_shadow_pipeline_impl;
    renderer_hooks::ensure_mask = &canvas_renderer_detail::ensure_mask_pipeline_impl;
    renderer_hooks::apply_effect_region = &canvas_renderer_detail::apply_effect_region_impl;
    renderer_hooks::apply_custom_effect_region =
        &canvas_renderer_detail::apply_custom_effect_region_impl;
    renderer_hooks::apply_mask = &canvas_renderer_detail::apply_mask_impl;
}

void register_surface_mesh_renderer_hooks() {
    renderer_hooks::ensure_surface_mesh =
        &canvas_renderer_detail::ensure_surface_mesh_pipeline_impl;
    renderer_hooks::draw_surface_mesh = &canvas_renderer_detail::draw_surface_mesh_impl;
}

CanvasRendererImpl::CanvasRendererImpl(nk_surface surface) : CanvasRendererImpl(surface, nullptr) {}

CanvasRendererImpl::CanvasRendererImpl(nk_surface surface,
                                       const nk_surface_frame_target *frame_target,
                                       const UiStreamBufferConfig &streams)
    : state_(new State) {
    state_->stream_config = streams;
    state_->surface = surface;
    if (!surface) {
        state_->error = "UI renderer requires a NativeKit surface";
        return;
    }
    const nkgpu_result created =
        frame_target
            ? nkgpu_renderer_create_for_frame_target(surface, frame_target, &state_->renderer)
            : nkgpu_renderer_create(surface, &state_->renderer);
    if (!gpu_result(*state_, created))
        return;
    state_->graphics_api = nkgpu_query_graphics_api(state_->renderer);
}

CanvasRendererImpl::CanvasRendererImpl(HeadlessTag, const UiStreamBufferConfig &streams)
    : state_(new State) {
    state_->stream_config = streams;
    state_->surface = 0;
    state_->headless = true;
    const nkgpu_result created = nkgpu_renderer_create_headless(&state_->renderer);
    if (!gpu_result(*state_, created))
        return;
    state_->graphics_api = nkgpu_query_graphics_api(state_->renderer);
}

CanvasRendererImpl::~CanvasRendererImpl() {
    if (!state_)
        return;
    if (state_->in_frame)
        endFrame();
    if (state_->renderer.id) {
        if (state_->headless_target.color.id)
            nkgpu_image_destroy(state_->renderer, state_->headless_target.color);
        state_->headless_target = {};
        state_->geometry.reset();
        nkgpu_renderer_destroy(state_->renderer);
    }
    delete state_;
}

bool CanvasRendererImpl::initialize() {
    if (!state_ || !state_->renderer.id)
        return fail(*state_, "NativeKit GPU renderer creation failed");
    if (state_->initialized)
        return fail(*state_, "UI renderer is already initialized");

    if (!create_shader(*state_, shader_source::ui_fill_default_table, state_->ui_fill_shader) ||
        !create_shader(*state_, shader_source::ui_glyph_default_table, state_->ui_glyph_shader) ||
        !create_shader(*state_, shader_source::ui_shadow_default_table, state_->ui_shadow_shader))
        return false;

    const auto premultiplied = premultiplied_blend();
    PipelineOptions quad_options{};
    quad_options.blend = &premultiplied;
    quad_options.instanced = true;
    constexpr VertexAttribute quad_attributes[] = {
        {0, offsetof(QuadInstance, corners), NKGPU_VERTEXFORMAT_FLOAT4},
        {1, offsetof(QuadInstance, corners) + 4 * sizeof(float), NKGPU_VERTEXFORMAT_FLOAT4},
        {2, offsetof(QuadInstance, uv), NKGPU_VERTEXFORMAT_FLOAT4},
        {3, offsetof(QuadInstance, uv) + 4 * sizeof(float), NKGPU_VERTEXFORMAT_FLOAT4},
        {4, offsetof(QuadInstance, color), NKGPU_VERTEXFORMAT_FLOAT4},
        {5, offsetof(QuadInstance, params), NKGPU_VERTEXFORMAT_FLOAT4},
        {6, offsetof(QuadInstance, clip), NKGPU_VERTEXFORMAT_SHORT4N},
        {7, offsetof(QuadInstance, radii), NKGPU_VERTEXFORMAT_FLOAT4}};
    // Only shadows consume the final attribute (the four corner radii).
    const auto paint_attributes = std::span{quad_attributes}.first<7>();

    if (!create_pipeline(*state_, state_->ui_fill_shader, sizeof(QuadInstance), paint_attributes,
                         quad_options, state_->ui_fill_pipeline) ||
        !create_pipeline(*state_, state_->ui_glyph_shader, sizeof(QuadInstance), paint_attributes,
                         quad_options, state_->ui_glyph_pipeline) ||
        !create_pipeline(*state_, state_->ui_shadow_shader, sizeof(QuadInstance), quad_attributes,
                         quad_options, state_->ui_shadow_pipeline))
        return false;

    const auto nearest = NKGPU_FILTER_NEAREST;
    const auto linear = NKGPU_FILTER_LINEAR;
    const auto clamp = NKGPU_WRAP_CLAMP_TO_EDGE;
    if (!gpu_result(*state_, nkgpu_sampler_create(state_->renderer, nearest, nearest, clamp, clamp,
                                                  &state_->sampler)) ||
        !gpu_result(*state_, nkgpu_sampler_create(state_->renderer, linear, linear, clamp, clamp,
                                                  &state_->glyph_sampler)) ||
        !gpu_result(*state_, nkgpu_sampler_create(state_->renderer, linear, linear, clamp, clamp,
                                                  &state_->surface_sampler)) ||
        !gpu_result(*state_, nkgpu_sampler_create(state_->renderer, nearest, nearest, clamp, clamp,
                                                  &state_->white_sampler)))
        return false;
    const std::array<uint8_t, 4> white{255, 255, 255, 255};
    if (!gpu_result(*state_,
                    nkgpu_image_create(state_->renderer, 1, 1, NKGPU_IMAGEFORMAT_RGBA8,
                                       white.data(), white.size(), 0, &state_->white_image)))
        return false;
    const auto &config = state_->stream_config;
    const uint64_t initial_bytes = uint64_t{config.vertex_page_bytes} +
                                   uint64_t{config.small_vertex_page_bytes} * 2 +
                                   config.index_page_bytes;
    const auto valid_page = [](uint32_t bytes) {
        return bytes && !(bytes & 3) && bytes <= uint32_t{INT32_MAX};
    };
    if (!valid_page(config.vertex_page_bytes) || !valid_page(config.small_vertex_page_bytes) ||
        !valid_page(config.index_page_bytes) || initial_bytes > config.memory_budget_bytes)
        return fail(*state_, "invalid UI stream buffer configuration");
    const auto create_stream = [this](size_t index, uint32_t size, nkgpu_buffer_usage usage,
                                      nkgpu_buffer &buffer) {
        if (!gpu_result(*state_,
                        nkgpu_buffer_create_stream(state_->renderer, size, usage, &buffer)))
            return false;
        auto &pool = state_->streams[index];
        pool.usage = usage;
        pool.page_bytes = size;
        pool.pages.push_back(buffer);
        state_->stream_bytes += size;
        return true;
    };
    if (!create_stream(0, config.vertex_page_bytes, NKGPU_BUFFER_VERTEX, state_->solid_vertices) ||
        !create_stream(1, config.small_vertex_page_bytes, NKGPU_BUFFER_VERTEX,
                       state_->composite_vertices) ||
        !create_stream(2, config.small_vertex_page_bytes, NKGPU_BUFFER_VERTEX,
                       state_->surface_mesh_vertices) ||
        !create_stream(3, config.index_page_bytes, NKGPU_BUFFER_INDEX, state_->indices))
        return false;
    state_->stats.gpu_resources = 31;
    state_->supports_base_instance = nkgpu_supports_base_instance(state_->renderer) != 0;
    state_->initialized = true;
    return true;
}

nkgpu_renderer CanvasRendererImpl::gpuRenderer() const {
    return state_ ? state_->renderer : nkgpu_renderer{};
}

bool CanvasRendererImpl::valid() const {
    return state_ && state_->initialized && !lost();
}

bool CanvasRendererImpl::lost() const {
    if (!state_ || !state_->renderer.id)
        return false;
    nkgpu_renderer_state renderer_state = NKGPU_RENDERER_READY;
    return nkgpu_renderer_get_state(state_->renderer, &renderer_state) == NKGPU_OK &&
           renderer_state == NKGPU_RENDERER_LOST;
}

bool CanvasRendererImpl::encodePassCommands() {
    if (!state_ || !state_->in_frame || state_->in_pass || state_->recording)
        return state_ ? fail(*state_, "pass encoding requires an immediate frame between passes")
                      : false;
    state_->encoding_pass = true;
    return true;
}

bool CanvasRendererImpl::beginFrame(bool record, const nk_surface_frame_target *frame_target) {
    if (!valid() || state_->in_frame)
        return fail(*state_, "invalid UI frame state");
    state_->resource_limited = false;
    state_->error.clear();
    for (auto &pool : state_->streams) {
        pool.cursor = 0;
        pool.cursor_known = false;
    }
    recycle_transient_targets(*state_);
    state_->target_aliases.clear();
    ++state_->frame_serial;
    if (!state_->frame_serial)
        ++state_->frame_serial;
    for (auto &pass : state_->prepared_passes)
        pass.prepared = false;
    state_->recording = record;
    state_->encoding_pass = false;
    state_->has_frame_target = frame_target != nullptr;
    if (frame_target)
        state_->frame_target = *frame_target;
    else
        state_->frame_target = {};
    state_->record_commands.clear();
    if (record) {
        if (!gpu_result(*state_, nkgpu_batch_begin(state_->renderer, &state_->batch))) {
            state_->recording = false;
            return false;
        }
        ++state_->stats.recorded_frames;
    } else if (!gpu_result(*state_,
                           (frame_target && !state_->headless)
                               ? nkgpu_frame_begin_with_target(state_->renderer, frame_target)
                               : nkgpu_frame_begin(state_->renderer))) {
        state_->recording = false;
        return false;
    }
    state_->in_frame = true;
    state_->in_pass = false;
    return true;
}

bool CanvasRendererImpl::registerCustomEffect(const CustomEffectRegistration &registration) {
    if (!state_->initialized)
        return fail(*state_, "custom effects require an initialized UI renderer");
    if (!registration.registration_id || !registration.name ||
        state_->custom_effects.find(registration.registration_id) != state_->custom_effects.end())
        return fail(*state_, "custom effect registration ID is invalid or already registered");
    State::CustomEffect implementation{};
    implementation.registration_id = registration.registration_id;
    implementation.parameter_components = registration.parameter_components;
    implementation.pass_count = registration.pass_count;
    implementation.sampling_inputs = registration.sampling_inputs;
    implementation.ink_overflow = registration.ink_overflow;
    if (!create_custom_effect(*state_, registration, implementation.shader,
                              implementation.pipeline))
        return false;
    state_->custom_effects.emplace(registration.registration_id, implementation);
    return true;
}

bool CanvasRendererImpl::endFrame() {
    if (!state_ || !state_->in_frame)
        return true;
    if (state_->in_pass && !endPass())
        return false;
    state_->encoding_pass = false;
    if (state_->recording) {
        const bool sealed = gpu_result(*state_, nkgpu_batch_seal(state_->batch));
        const bool submitted =
            sealed &&
            gpu_result(*state_, nkgpu_batch_submit(state_->renderer, state_->batch,
                                                   state_->has_frame_target ? &state_->frame_target
                                                                            : nullptr));
        /* The batch is always released, including after a failed submission. */
        nkgpu_batch_destroy(state_->batch);
        state_->batch = {};
        state_->record_commands.clear();
        state_->recording = false;
        state_->has_frame_target = false;
        state_->in_frame = false;
        trim_image_cache(*state_);
        trim_atlas_cache(*state_);
        trim_surfaces(*state_);
        trim_depth_scratch(*state_);
        return sealed && submitted;
    }
    if (!gpu_result(*state_, nkgpu_end_frame_deferred_present(state_->renderer)))
        return false;
    state_->in_frame = false;
    state_->has_frame_target = false;
    trim_image_cache(*state_);
    trim_atlas_cache(*state_);
    trim_surfaces(*state_);
    trim_depth_scratch(*state_);
    return true;
}

void CanvasRendererImpl::abortFrame() {
    if (!state_ || !state_->in_frame)
        return;
    if (state_->batch.id)
        nkgpu_batch_destroy(state_->batch);
    state_->batch = {};
    state_->record_commands.clear();
    nkgpu_frame_abort(state_->renderer);
    state_->recording = false;
    state_->encoding_pass = false;
    state_->in_pass = false;
    state_->in_frame = false;
    state_->has_frame_target = false;
    // Cached passes inserted during this frame may never have executed.
    for (auto it = state_->effect_cache.begin(); it != state_->effect_cache.end();) {
        if (it->second.last_used_frame == state_->frame_serial) {
            destroy_cached_effect(*state_, it->second);
            it = state_->effect_cache.erase(it);
        } else
            ++it;
    }
    for (auto it = state_->raster_cache.begin(); it != state_->raster_cache.end();) {
        if (it->second.last_used_frame == state_->frame_serial) {
            it = erase_raster_cache_entry(*state_, it);
        } else
            ++it;
    }
    state_->target_aliases.clear();
    for (auto &[id, surface] : state_->surfaces)
        surface.generation = 0;
}

bool CanvasRendererImpl::resourceLimited() const {
    return state_ && state_->resource_limited;
}

CanvasRendererStats CanvasRendererImpl::stats() const {
    if (!state_)
        return {};
    CanvasRendererStats stats = state_->stats;
    stats.atlas_pages = state_->atlases.size();
    stats.atlas_bytes = 0;
    for (const auto &[key, atlas] : state_->atlases) {
        (void)key;
        stats.atlas_bytes += atlas.pixels.size();
    }
    stats.transient_target_pool_hits = state_->transient_target_pool_hits;
    stats.transient_target_pool_misses = state_->transient_target_pool_misses;
    stats.transient_target_pool_count = pooled_transient_target_count(*state_);
    stats.transient_target_pool_bytes = pooled_transient_target_bytes(*state_);
    stats.effect_cache_hits = state_->effect_cache_hits;
    stats.effect_cache_misses = state_->effect_cache_misses;
    stats.effect_cache_entries = state_->effect_cache.size();
    stats.effect_cache_bytes = cached_effect_bytes(*state_);
    stats.raster_cache_hits = state_->raster_cache_hits;
    stats.raster_cache_misses = state_->raster_cache_misses;
    stats.raster_cache_entries = state_->raster_cache.size();
    stats.surface_targets_live = state_->surfaces.size();
    stats.raster_cache_bytes = cached_raster_bytes(*state_);
    stats.cache_resources = cache_resources(*state_);
    if (state_->renderer.id) {
        nkgpu_renderer_stats gpu{};
        if (nkgpu_renderer_get_stats(state_->renderer, &gpu) == NKGPU_OK) {
            stats.gpu = {gpu.frames,
                         gpu.passes,
                         gpu.draw_calls,
                         gpu.buffers_live,
                         gpu.images_live,
                         gpu.samplers_live,
                         gpu.shaders_live,
                         gpu.pipelines_live,
                         gpu.render_targets_live,
                         gpu.buffer_bytes,
                         gpu.image_bytes,
                         gpu.render_target_bytes,
                         gpu.upload_bytes,
                         gpu.resource_creations,
                         gpu.resource_destructions,
                         gpu.surface_recreations,
                         gpu.device_losses,
                         gpu.failed_allocations};
        }
    }
    return stats;
}

const char *CanvasRendererImpl::lastError() const {
    return state_ ? state_->error.c_str() : "UI renderer is unavailable";
}

std::unique_ptr<CanvasRenderer> create_canvas_renderer(nk_surface surface) {
    if (!surface)
        return nullptr;
    return std::make_unique<CanvasRendererImpl>(surface);
}

std::unique_ptr<CanvasRenderer>
create_canvas_renderer(nk_surface surface, const nk_surface_frame_target *frame_target) {
    if (!surface)
        return nullptr;
    return std::make_unique<CanvasRendererImpl>(surface, frame_target);
}

std::unique_ptr<CanvasRenderer> create_canvas_renderer(nk_surface surface,
                                                       const nk_surface_frame_target *frame_target,
                                                       const UiStreamBufferConfig &streams) {
    if (!surface)
        return nullptr;
    return std::make_unique<CanvasRendererImpl>(surface, frame_target, streams);
}

std::unique_ptr<CanvasRenderer>
create_headless_canvas_renderer(const UiStreamBufferConfig &streams) {
    return std::make_unique<CanvasRendererImpl>(CanvasRendererImpl::HeadlessTag{}, streams);
}

} // namespace nkcanvas
