#include "nativekit.h"
#include "nativekit_graphics.h"
#include "nativekit_gpu.h"
#include "nativekit_canvas.h"
#include "nativekit_window.h"
#include "surface_frame.h"
#include "testing.h"

#if defined(__EMSCRIPTEN__) || defined(__ANDROID__)
#include <GLES3/gl3.h>
#elif defined(__APPLE__)
#define GL_SILENCE_DEPRECATION
#include <OpenGL/gl3.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <GL/gl.h>
#else
#include <GL/gl.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <thread>
#include <string>
#include <vector>

#ifndef NKCANVAS_TEST_FONT_PATH
#error NKCANVAS_TEST_FONT_PATH is required
#endif

template <class T> void append(std::vector<uint8_t> &bytes, const T &value) {
    const size_t offset = bytes.size();
    bytes.resize(offset + sizeof(value));
    std::memcpy(bytes.data() + offset, &value, sizeof(value));
}

nkcanvas_layer_command make_layer(float opacity, float x = 0.0f, float y = 0.0f, float width = 0.0f,
                              float height = 0.0f, nkcanvas_layer_flags flags = 0) {
    nkcanvas_layer_command layer{};
    layer.header = {NKCANVAS_COMMAND_BEGIN_LAYER, NKCANVAS_LAYER_COMMAND_VERSION, sizeof(layer)};
    layer.opacity = opacity;
    layer.composite_mode = NKCANVAS_COMPOSITE_SOURCE_OVER;
    layer.x = x;
    layer.y = y;
    layer.width = width;
    layer.height = height;
    layer.flags = flags;
    return layer;
}

void append_layer(std::vector<uint8_t> &bytes, nkcanvas_layer_command layer,
                  std::initializer_list<nkcanvas_effect_op_command> foreground = {},
                  std::initializer_list<nkcanvas_effect_op_command> backdrop = {}) {
    layer.foreground_count = static_cast<uint32_t>(foreground.size());
    layer.backdrop_count = static_cast<uint32_t>(backdrop.size());
    layer.header.size = static_cast<uint32_t>(
        sizeof(layer) + (foreground.size() + backdrop.size()) * sizeof(nkcanvas_effect_op_command));
    append(bytes, layer);
    for (const auto &operation : foreground)
        append(bytes, operation);
    for (const auto &operation : backdrop)
        append(bytes, operation);
}

struct PixelBounds {
    int min_x = 0;
    int min_y = 0;
    int max_x = -1;
    int max_y = -1;

    int width() const { return max_x >= min_x ? max_x - min_x + 1 : 0; }
    int height() const { return max_y >= min_y ? max_y - min_y + 1 : 0; }
};

static int run_renderer_tests(nk_surface surface, nk_graphics_api api, bool stress_mode, int width, int height) {
    constexpr uint32_t stress_seed = 0x51B6A7E1u;
    uint32_t stress_random = stress_seed;
    auto next_stress_random = [&]() {
        stress_random = stress_random * 1664525u + 1013904223u;
        return stress_random;
    };
    constexpr std::array<float, 6> pixel_scales{1.0f, 1.25f, 1.5f, 2.0f, 1.0f, 2.0f};
    const nkcanvas_path_element path_elements[] = {
        {NKCANVAS_PATH_MOVE_TO, {12.0f, 12.0f}},
        {NKCANVAS_PATH_LINE_TO, {244.0f, 12.0f}},
        {NKCANVAS_PATH_LINE_TO, {244.0f, 180.0f}},
        {NKCANVAS_PATH_LINE_TO, {12.0f, 180.0f}},
        {NKCANVAS_PATH_CLOSE, {}},
    };
    const uint8_t image_pixels[] = {30, 90, 240, 255};
    const nkcanvas_gradient_stop gradient_stops[] = {
        {0.0f, {1.0f, 0.08f, 0.04f, 1.0f}},
        {0.5f, {0.95f, 0.8f, 0.08f, 1.0f}},
        {1.0f, {0.08f, 0.25f, 1.0f, 1.0f}},
    };
    nkcanvas_resource path{}, paint{}, gradient_paint{}, stroke_paint{}, image{}, fonts{}, text{},
        scale_text{};
    nkcanvas_display_list list{};
    nkcanvas_display_list scale_list{};
    nkcanvas_display_list drop_shadow_list{};
    nkcanvas_display_list mask_list{};
    nkcanvas_display_list image_mask_list{};
    nkcanvas_display_list backdrop_list{};
    nkcanvas_display_list custom_effect_list{};
    nkcanvas_display_list box_shadow_list{};
    nkcanvas_display_list box_shadow_probe_list{};
    nkcanvas_display_list drop_shadow_probe_list{};
    nkcanvas_renderer renderer{};
    if (nkcanvas_path_create(path_elements, 5, &path) != NKCANVAS_OK ||
        nkcanvas_paint_create_solid({0.08f, 0.45f, 0.16f, 1.0f}, &paint) != NKCANVAS_OK ||
        nkcanvas_paint_create_linear_gradient(12.0f, 0.0f, 244.0f, 0.0f, gradient_stops,
                                          sizeof(gradient_stops) / sizeof(gradient_stops[0]),
                                          &gradient_paint) != NKCANVAS_OK ||
        nkcanvas_paint_create_solid({0.85f, 0.12f, 0.08f, 1.0f}, &stroke_paint) != NKCANVAS_OK ||
        nkcanvas_image_create(1, 1, NKCANVAS_IMAGE_RGBA8, image_pixels, sizeof(image_pixels), &image) !=
            NKCANVAS_OK ||
        nkcanvas_font_collection_create(&fonts) != NKCANVAS_OK ||
        nkcanvas_font_collection_add(fonts, NKCANVAS_TEST_FONT_PATH, NKCANVAS_FONT_FAMILY_DEFAULT) != NKCANVAS_OK ||
        nkcanvas_text_layout_create(fonts, "NativeKit direct text", 220.0f, 24.0f, &text) != NKCANVAS_OK ||
        nkcanvas_text_layout_create(fonts, "Scale", 100.0f, 18.0f, &scale_text) != NKCANVAS_OK ||
        nkcanvas_display_list_create(&list) != NKCANVAS_OK ||
        nkcanvas_display_list_create(&backdrop_list) != NKCANVAS_OK ||
        nkcanvas_display_list_create(&custom_effect_list) != NKCANVAS_OK ||
        nkcanvas_display_list_create(&box_shadow_list) != NKCANVAS_OK ||
        nkcanvas_renderer_create(&renderer) != NKCANVAS_OK)
        return 4;

    bool custom_effect_registered = false;
    if (api == NK_GRAPHICS_OPENGL) {
        static constexpr char custom_glsl410[] =
            "#version 410\n"
            "uniform vec4 effect_fs_params[5];\n"
            "uniform sampler2D tex_smp;\n"
            "layout(location = 0) in vec2 uv;\n"
            "layout(location = 0) out vec4 frag_color;\n"
            "void main() {\n"
            "    vec4 source = texture(tex_smp, uv);\n"
            "    frag_color = source * effect_fs_params[0].x;\n"
            "}\n";
        static constexpr char custom_glsl300es[] =
            "#version 300 es\n"
            "precision mediump float;\n"
            "uniform vec4 effect_fs_params[5];\n"
            "uniform sampler2D tex_smp;\n"
            "in vec2 uv;\n"
            "layout(location = 0) out vec4 frag_color;\n"
            "void main() {\n"
            "    vec4 source = texture(tex_smp, uv);\n"
            "    frag_color = source * effect_fs_params[0].x;\n"
            "}\n";
        nkcanvas_custom_effect_registration registration{};
        registration.struct_size = sizeof(registration);
        registration.registration_id = 77;
        registration.name = "smoke-multiply";
        registration.glsl410_fragment = custom_glsl410;
        registration.glsl300es_fragment = custom_glsl300es;
        registration.parameter_components = 1;
        registration.pass_count = 1;
        registration.sampling_inputs = 1;
        if (nkcanvas_renderer_register_custom_effect(renderer, &registration) != NKCANVAS_OK)
            return 5;
        custom_effect_registered = true;
    }
    if (custom_effect_registered) {
        std::vector<uint8_t> custom_commands;
        auto custom_layer = make_layer(1.0f, 72.0f, 82.0f, 112.0f, 70.0f,
                                       NKCANVAS_LAYER_ISOLATED | NKCANVAS_LAYER_HAS_BOUNDS);
        nkcanvas_effect_op_command custom_operation{};
        custom_operation.kind = NKCANVAS_EFFECT_CUSTOM;
        custom_operation.custom.registration_id = 77;
        custom_operation.custom.parameter_count = 1;
        custom_operation.custom.pass_count = 1;
        custom_operation.custom.sampling_inputs = 1;
        custom_operation.custom.parameters[0] = 1.0f;
        append_layer(custom_commands, custom_layer, {custom_operation});
        append(custom_commands,
               nkcanvas_draw_rect_command{
                   {NKCANVAS_COMMAND_DRAW_IMAGE, NKCANVAS_COMMAND_VERSION, sizeof(nkcanvas_draw_rect_command)},
                   image,
                   72.0f,
                   82.0f,
                   112.0f,
                   70.0f});
        append(custom_commands, nkcanvas_command_header{NKCANVAS_COMMAND_END_LAYER, NKCANVAS_COMMAND_VERSION,
                                                    sizeof(nkcanvas_command_header)});
        if (nkcanvas_display_list_submit(custom_effect_list, custom_commands.data(),
                                     custom_commands.size()) != NKCANVAS_OK)
            return 5;
    }
    if (nkcanvas_text_layout_set_text(text, "NativeKit updated text") != NKCANVAS_OK)
        return 4;

    std::vector<uint8_t> commands;
    append(commands, nkcanvas_resource_command{{NKCANVAS_COMMAND_SET_PAINT, NKCANVAS_COMMAND_VERSION,
                                            sizeof(nkcanvas_resource_command)},
                                           paint});
    append(commands, nkcanvas_resource_command{{NKCANVAS_COMMAND_DRAW_PATH, NKCANVAS_COMMAND_VERSION,
                                            sizeof(nkcanvas_resource_command)},
                                           path});
    append(commands, nkcanvas_transform_command{{NKCANVAS_COMMAND_SET_TRANSFORM, NKCANVAS_COMMAND_VERSION,
                                             sizeof(nkcanvas_transform_command)},
                                            {1.0f, 0.0f, 0.0f, 1.0f, 4.0f, 4.0f}});
    append(commands, nkcanvas_resource_command{{NKCANVAS_COMMAND_SET_PAINT, NKCANVAS_COMMAND_VERSION,
                                            sizeof(nkcanvas_resource_command)},
                                           gradient_paint});
    append(commands, nkcanvas_resource_command{{NKCANVAS_COMMAND_DRAW_PATH, NKCANVAS_COMMAND_VERSION,
                                            sizeof(nkcanvas_resource_command)},
                                           path});
    append(commands, nkcanvas_resource_command{{NKCANVAS_COMMAND_SET_PAINT, NKCANVAS_COMMAND_VERSION,
                                            sizeof(nkcanvas_resource_command)},
                                           stroke_paint});
    append(commands, nkcanvas_transform_command{{NKCANVAS_COMMAND_SET_TRANSFORM, NKCANVAS_COMMAND_VERSION,
                                             sizeof(nkcanvas_transform_command)},
                                            {1.0f, 0.0f, 0.0f, 1.0f, 2.0f, 2.0f}});
    append(commands, nkcanvas_stroke_path_command{{NKCANVAS_COMMAND_STROKE_PATH, NKCANVAS_COMMAND_VERSION,
                                               sizeof(nkcanvas_stroke_path_command)},
                                              path,
                                              5.0f,
                                              NKCANVAS_PATH_LINE_CAP_ROUND,
                                              NKCANVAS_PATH_LINE_JOIN_ROUND,
                                              10.0f});
    append(commands, nkcanvas_transform_command{{NKCANVAS_COMMAND_SET_TRANSFORM, NKCANVAS_COMMAND_VERSION,
                                             sizeof(nkcanvas_transform_command)},
                                            {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f}});
    append(commands, nkcanvas_draw_rect_command{{NKCANVAS_COMMAND_DRAW_TEXT_LAYOUT, NKCANVAS_COMMAND_VERSION,
                                             sizeof(nkcanvas_draw_rect_command)},
                                            text,
                                            28.0f,
                                            52.0f,
                                            0.0f,
                                            0.0f});
    append(commands, nkcanvas_draw_rect_command{{NKCANVAS_COMMAND_DRAW_TEXT_LAYOUT, NKCANVAS_COMMAND_VERSION,
                                             sizeof(nkcanvas_draw_rect_command)},
                                            scale_text,
                                            4.0f,
                                            140.0f,
                                            0.0f,
                                            0.0f});
    append(commands, make_layer(0.65f));
    append(commands, nkcanvas_draw_rect_command{{NKCANVAS_COMMAND_DRAW_IMAGE, NKCANVAS_COMMAND_VERSION,
                                             sizeof(nkcanvas_draw_rect_command)},
                                            image,
                                            72.0f,
                                            82.0f,
                                            112.0f,
                                            70.0f});
    append(commands, nkcanvas_command_header{NKCANVAS_COMMAND_END_LAYER, NKCANVAS_COMMAND_VERSION,
                                         sizeof(nkcanvas_command_header)});
    auto blur_layer =
        make_layer(1.0f, 72.0f, 82.0f, 112.0f, 70.0f, NKCANVAS_LAYER_ISOLATED | NKCANVAS_LAYER_HAS_BOUNDS);
    nkcanvas_effect_op_command blur_operation{};
    blur_operation.kind = NKCANVAS_EFFECT_BLUR;
    blur_operation.color_matrix[0] = 2.0f;
    append_layer(commands, blur_layer, {blur_operation});
    append(commands, nkcanvas_draw_rect_command{{NKCANVAS_COMMAND_DRAW_IMAGE, NKCANVAS_COMMAND_VERSION,
                                             sizeof(nkcanvas_draw_rect_command)},
                                            image,
                                            72.0f,
                                            82.0f,
                                            112.0f,
                                            70.0f});
    append(commands, nkcanvas_command_header{NKCANVAS_COMMAND_END_LAYER, NKCANVAS_COMMAND_VERSION,
                                         sizeof(nkcanvas_command_header)});
    if (nkcanvas_display_list_submit(list, commands.data(), commands.size()) != NKCANVAS_OK)
        return 5;
    if (nkcanvas_display_list_create(&drop_shadow_list) != NKCANVAS_OK)
        return 5;
    std::vector<uint8_t> drop_shadow_commands;
    auto drop_shadow_layer =
        make_layer(1.0f, 72.0f, 82.0f, 112.0f, 70.0f, NKCANVAS_LAYER_ISOLATED | NKCANVAS_LAYER_HAS_BOUNDS);
    nkcanvas_effect_op_command drop_shadow_operation{};
    drop_shadow_operation.kind = NKCANVAS_EFFECT_DROP_SHADOW;
    drop_shadow_operation.color_matrix[0] = 2.0f;
    drop_shadow_operation.color_matrix[3] = 6.0f;
    drop_shadow_operation.color_matrix[7] = 0.35f;
    append_layer(drop_shadow_commands, drop_shadow_layer, {drop_shadow_operation});
    append(drop_shadow_commands,
           nkcanvas_draw_rect_command{
               {NKCANVAS_COMMAND_DRAW_IMAGE, NKCANVAS_COMMAND_VERSION, sizeof(nkcanvas_draw_rect_command)},
               image,
               72.0f,
               82.0f,
               112.0f,
               70.0f});
    append(drop_shadow_commands, nkcanvas_command_header{NKCANVAS_COMMAND_END_LAYER, NKCANVAS_COMMAND_VERSION,
                                                     sizeof(nkcanvas_command_header)});
    if (nkcanvas_display_list_submit(drop_shadow_list, drop_shadow_commands.data(),
                                 drop_shadow_commands.size()) != NKCANVAS_OK)
        return 5;
    if (nkcanvas_display_list_create(&mask_list) != NKCANVAS_OK)
        return 5;
    std::vector<uint8_t> mask_commands;
    auto rounded_mask_layer =
        make_layer(1.0f, 72.0f, 82.0f, 112.0f, 70.0f, NKCANVAS_LAYER_ISOLATED | NKCANVAS_LAYER_HAS_BOUNDS);
    rounded_mask_layer.mask.kind = NKCANVAS_MASK_ROUNDED_RECT;
    rounded_mask_layer.mask.values[0] = 10.0f;
    append_layer(mask_commands, rounded_mask_layer);
    append(mask_commands, nkcanvas_draw_rect_command{{NKCANVAS_COMMAND_DRAW_IMAGE, NKCANVAS_COMMAND_VERSION,
                                                  sizeof(nkcanvas_draw_rect_command)},
                                                 image,
                                                 72.0f,
                                                 82.0f,
                                                 112.0f,
                                                 70.0f});
    append(mask_commands, nkcanvas_command_header{NKCANVAS_COMMAND_END_LAYER, NKCANVAS_COMMAND_VERSION,
                                              sizeof(nkcanvas_command_header)});
    if (nkcanvas_display_list_submit(mask_list, mask_commands.data(), mask_commands.size()) != NKCANVAS_OK)
        return 5;
    if (nkcanvas_display_list_create(&image_mask_list) != NKCANVAS_OK)
        return 5;
    std::vector<uint8_t> image_mask_commands;
    nkcanvas_layer_command image_mask_layer = rounded_mask_layer;
    image_mask_layer.mask.kind = NKCANVAS_MASK_IMAGE;
    image_mask_layer.mask.image = image;
    append_layer(image_mask_commands, image_mask_layer);
    append(image_mask_commands,
           nkcanvas_draw_rect_command{
               {NKCANVAS_COMMAND_DRAW_IMAGE, NKCANVAS_COMMAND_VERSION, sizeof(nkcanvas_draw_rect_command)},
               image,
               72.0f,
               82.0f,
               112.0f,
               70.0f});
    append(image_mask_commands, nkcanvas_command_header{NKCANVAS_COMMAND_END_LAYER, NKCANVAS_COMMAND_VERSION,
                                                    sizeof(nkcanvas_command_header)});
    if (nkcanvas_display_list_submit(image_mask_list, image_mask_commands.data(),
                                 image_mask_commands.size()) != NKCANVAS_OK)
        return 5;
    std::vector<uint8_t> backdrop_commands;
    append(backdrop_commands, nkcanvas_draw_rect_command{{NKCANVAS_COMMAND_DRAW_IMAGE, NKCANVAS_COMMAND_VERSION,
                                                      sizeof(nkcanvas_draw_rect_command)},
                                                     image,
                                                     72.0f,
                                                     82.0f,
                                                     112.0f,
                                                     70.0f});
    auto backdrop_layer =
        make_layer(1.0f, 72.0f, 82.0f, 112.0f, 70.0f, NKCANVAS_LAYER_ISOLATED | NKCANVAS_LAYER_HAS_BOUNDS);
    nkcanvas_effect_op_command backdrop_operation{};
    backdrop_operation.kind = NKCANVAS_EFFECT_COLOR_MATRIX;
    backdrop_operation.color_matrix[0] = 1.0f;
    backdrop_operation.color_matrix[6] = 1.0f;
    backdrop_operation.color_matrix[12] = 1.0f;
    backdrop_operation.color_matrix[18] = 1.0f;
    backdrop_operation.color_matrix[4] = 0.1f;
    append_layer(backdrop_commands, backdrop_layer, {}, {backdrop_operation});
    append(backdrop_commands, nkcanvas_draw_rect_command{{NKCANVAS_COMMAND_DRAW_IMAGE, NKCANVAS_COMMAND_VERSION,
                                                      sizeof(nkcanvas_draw_rect_command)},
                                                     image,
                                                     72.0f,
                                                     82.0f,
                                                     112.0f,
                                                     70.0f});
    append(backdrop_commands, nkcanvas_command_header{NKCANVAS_COMMAND_END_LAYER, NKCANVAS_COMMAND_VERSION,
                                                  sizeof(nkcanvas_command_header)});
    if (nkcanvas_display_list_submit(backdrop_list, backdrop_commands.data(),
                                 backdrop_commands.size()) != NKCANVAS_OK)
        return 5;
    std::vector<uint8_t> box_shadow_commands;
    append(box_shadow_commands,
           nkcanvas_transform_command{
               {NKCANVAS_COMMAND_SET_TRANSFORM, NKCANVAS_COMMAND_VERSION, sizeof(nkcanvas_transform_command)},
               {0.98f, 0.12f, -0.08f, 0.98f, 18.0f, 18.0f}});
    append(box_shadow_commands,
           nkcanvas_scalar_command{
               {NKCANVAS_COMMAND_SET_GLOBAL_ALPHA, NKCANVAS_COMMAND_VERSION, sizeof(nkcanvas_scalar_command)},
               0.78f});
    append(box_shadow_commands, nkcanvas_rect_command{{NKCANVAS_COMMAND_CLIP_RECT, NKCANVAS_COMMAND_VERSION,
                                                   sizeof(nkcanvas_rect_command)},
                                                  18.0f,
                                                  18.0f,
                                                  180.0f,
                                                  130.0f});
    nkcanvas_draw_box_shadow_command box_shadow_command{
        {NKCANVAS_COMMAND_DRAW_BOX_SHADOW, NKCANVAS_COMMAND_VERSION, sizeof(nkcanvas_draw_box_shadow_command)},
        34.0f,
        34.0f,
        92.0f,
        58.0f,
        3.0f,
        4.0f,
        4.0f,
        5.0f,
        {3.0f, 9.0f, 15.0f, 6.0f},
        {0.04f, 0.08f, 0.16f, 0.72f}};
    append(box_shadow_commands, box_shadow_command);
    nkcanvas_draw_box_shadow_command crisp_shadow_command = box_shadow_command;
    crisp_shadow_command.x = 142.0f;
    crisp_shadow_command.y = 42.0f;
    crisp_shadow_command.blur_sigma = 0.0f;
    crisp_shadow_command.spread = -2.0f;
    crisp_shadow_command.radii[0] = 12.0f;
    crisp_shadow_command.radii[1] = 4.0f;
    crisp_shadow_command.radii[2] = 8.0f;
    crisp_shadow_command.radii[3] = 2.0f;
    append(box_shadow_commands, crisp_shadow_command);
    if (nkcanvas_display_list_submit(box_shadow_list, box_shadow_commands.data(),
                                 box_shadow_commands.size()) != NKCANVAS_OK)
        return 5;

    // Pixel probes: an opaque red box shadow on a cleared target, and a
    // drop shadow whose offset exceeds its blur extent (no top margin).
    if (nkcanvas_display_list_create(&box_shadow_probe_list) != NKCANVAS_OK ||
        nkcanvas_display_list_create(&drop_shadow_probe_list) != NKCANVAS_OK)
        return 5;
    std::vector<uint8_t> box_shadow_probe_commands;
    append(box_shadow_probe_commands,
           nkcanvas_draw_box_shadow_command{{NKCANVAS_COMMAND_DRAW_BOX_SHADOW, NKCANVAS_COMMAND_VERSION,
                                         sizeof(nkcanvas_draw_box_shadow_command)},
                                        40.0f,
                                        40.0f,
                                        60.0f,
                                        40.0f,
                                        0.0f,
                                        0.0f,
                                        4.0f,
                                        0.0f,
                                        {0.0f, 0.0f, 0.0f, 0.0f},
                                        {1.0f, 0.0f, 0.0f, 1.0f}});
    if (nkcanvas_display_list_submit(box_shadow_probe_list, box_shadow_probe_commands.data(),
                                 box_shadow_probe_commands.size()) != NKCANVAS_OK)
        return 5;
    const nkcanvas_path_element probe_path_elements[] = {
        {NKCANVAS_PATH_MOVE_TO, {40.0f, 100.0f}},
        {NKCANVAS_PATH_LINE_TO, {100.0f, 100.0f}},
        {NKCANVAS_PATH_LINE_TO, {100.0f, 140.0f}},
        {NKCANVAS_PATH_LINE_TO, {40.0f, 140.0f}},
        {NKCANVAS_PATH_CLOSE, {}},
    };
    nkcanvas_resource probe_path{}, probe_paint{};
    if (nkcanvas_path_create(probe_path_elements, 5, &probe_path) != NKCANVAS_OK ||
        nkcanvas_paint_create_solid({0.0f, 1.0f, 0.0f, 0.5f}, &probe_paint) != NKCANVAS_OK)
        return 5;
    std::vector<uint8_t> drop_shadow_probe_commands;
    nkcanvas_effect_op_command drop_shadow_probe{};
    drop_shadow_probe.kind = NKCANVAS_EFFECT_DROP_SHADOW;
    drop_shadow_probe.color_matrix[0] = 1.0f;
    drop_shadow_probe.color_matrix[3] = 10.0f;
    drop_shadow_probe.color_matrix[4] = 1.0f;
    drop_shadow_probe.color_matrix[7] = 1.0f;
    append_layer(drop_shadow_probe_commands,
                 make_layer(1.0f, 40.0f, 100.0f, 60.0f, 40.0f,
                            NKCANVAS_LAYER_ISOLATED | NKCANVAS_LAYER_HAS_BOUNDS),
                 {drop_shadow_probe});
    append(drop_shadow_probe_commands,
           nkcanvas_resource_command{{NKCANVAS_COMMAND_SET_PAINT, NKCANVAS_COMMAND_VERSION,
                                  sizeof(nkcanvas_resource_command)},
                                 probe_paint});
    append(drop_shadow_probe_commands,
           nkcanvas_resource_command{{NKCANVAS_COMMAND_DRAW_PATH, NKCANVAS_COMMAND_VERSION,
                                  sizeof(nkcanvas_resource_command)},
                                 probe_path});
    append(drop_shadow_probe_commands,
           nkcanvas_command_header{NKCANVAS_COMMAND_END_LAYER, NKCANVAS_COMMAND_VERSION,
                               sizeof(nkcanvas_command_header)});
    if (nkcanvas_display_list_submit(drop_shadow_probe_list, drop_shadow_probe_commands.data(),
                                 drop_shadow_probe_commands.size()) != NKCANVAS_OK ||
        nkcanvas_resource_destroy(probe_paint) != NKCANVAS_OK ||
        nkcanvas_resource_destroy(probe_path) != NKCANVAS_OK)
        return 5;
    if (nkcanvas_display_list_create(&scale_list) != NKCANVAS_OK)
        return 5;
    std::vector<uint8_t> scale_commands;
    append(scale_commands,
           nkcanvas_draw_rect_command{{NKCANVAS_COMMAND_DRAW_TEXT_LAYOUT, NKCANVAS_COMMAND_VERSION,
                                   sizeof(nkcanvas_draw_rect_command)},
                                  scale_text,
                                  4.0f,
                                  40.0f,
                                  0.0f,
                                  0.0f});
    if (nkcanvas_display_list_submit(scale_list, scale_commands.data(), scale_commands.size()) !=
        NKCANVAS_OK)
        return 5;
    if (nkcanvas_resource_destroy(image) != NKCANVAS_OK || nkcanvas_resource_destroy(stroke_paint) != NKCANVAS_OK ||
        nkcanvas_resource_destroy(gradient_paint) != NKCANVAS_OK ||
        nkcanvas_resource_destroy(paint) != NKCANVAS_OK || nkcanvas_resource_destroy(path) != NKCANVAS_OK)
        return 5;

    nkcanvas_text_metrics stable_metrics{};
    nkcanvas_text_position stable_start{}, stable_end{};
    nkcanvas_text_caret stable_caret{};
    std::array<uint8_t, sizeof(nkcanvas_text_rect) * 8> stable_selection{};
    uint32_t stable_selection_bytes = static_cast<uint32_t>(stable_selection.size());
    if (nkcanvas_text_layout_measure(scale_text, &stable_metrics) != NKCANVAS_OK ||
        nkcanvas_text_layout_hit_test(scale_text, 5.0f, 8.0f, &stable_start) != NKCANVAS_OK ||
        nkcanvas_text_layout_hit_test(scale_text, 70.0f, 8.0f, &stable_end) != NKCANVAS_OK ||
        nkcanvas_text_layout_caret(scale_text, stable_start, &stable_caret) != NKCANVAS_OK ||
        nkcanvas_text_layout_get_selection_rects(scale_text, stable_start, stable_end,
                                             stable_selection.data(),
                                             &stable_selection_bytes) != NKCANVAS_OK)
        return 5;

    bool image_cache_tested = false;
    int result = 0;
    int frames = 0;
    std::array<uint64_t, 6> resource_highwater{};
    const int frame_limit = stress_mode ? 120 : 30;
    while (!result && frames < frame_limit) {
        const float pixel_scale = pixel_scales[static_cast<size_t>(frames) % pixel_scales.size()];
        if (stress_mode && frames % 7 == 0) {
            char updated_text[64]{};
            std::snprintf(updated_text, sizeof(updated_text), "Typed frame %03d", frames);
            if (nkcanvas_text_layout_set_text(text, updated_text) != NKCANVAS_OK)
                result = 21;
        }
        if (result)
            break;
        const nkcanvas_frame_info frame_info{
            sizeof(frame_info), width / pixel_scale, height / pixel_scale, width, height,
            pixel_scale};
        if (!image_cache_tested) {
            nkcanvas_display_list retained_image_list{};
            nkcanvas_renderer_stats pressure_stats{};
            // Each destroyed source has a fresh resource generation. Its GPU upload must be bounded.
            for (int index = 0; index < 140 && !result; ++index) {
                nkcanvas_resource source{};
                nkcanvas_display_list image_list{};
                const uint8_t pixels[] = {static_cast<uint8_t>(index == 0 ? 30 : 240), 90,
                                          static_cast<uint8_t>(index == 0 ? 240 : 30), 255};
                if (nkcanvas_image_create(1, 1, NKCANVAS_IMAGE_RGBA8, pixels, sizeof(pixels), &source) != NKCANVAS_OK ||
                    nkcanvas_display_list_create(&image_list) != NKCANVAS_OK) { result = 32; break; }
                std::vector<uint8_t> image_commands;
                append(image_commands, nkcanvas_draw_rect_command{{NKCANVAS_COMMAND_DRAW_IMAGE, NKCANVAS_COMMAND_VERSION,
                    sizeof(nkcanvas_draw_rect_command)}, source, 0.0f, 0.0f, 16.0f, 16.0f});
                if (nkcanvas_display_list_submit(image_list, image_commands.data(), image_commands.size()) != NKCANVAS_OK ||
                    nkcanvas_renderer_render_frame(renderer, image_list, surface, &frame_info) != NKCANVAS_OK) result = 32;
                nkcanvas_resource_destroy(source);
                if (index == 0) retained_image_list = image_list;
                else nkcanvas_display_list_destroy(image_list);
            }
            if (!result && (nkcanvas_renderer_get_stats(renderer, &pressure_stats) != NKCANVAS_OK ||
                            pressure_stats.gpu.images_live > 130)) result = 32;
            // The retained list can rebuild an evicted upload even after its external source was destroyed.
            if (!result && nkcanvas_renderer_render_frame(renderer, retained_image_list, surface, &frame_info) != NKCANVAS_OK)
                result = 32;
            uint8_t restored_pixel[4]{};
            glReadPixels(8, height - 8, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, restored_pixel);
            if (!result && restored_pixel[2] <= restored_pixel[0]) result = 32;
            nkcanvas_renderer_stats restored_stats{};
            if (!result && (nkcanvas_renderer_get_stats(renderer, &restored_stats) != NKCANVAS_OK ||
                            restored_stats.gpu.resource_creations <= pressure_stats.gpu.resource_creations)) result = 32;
            for (int index = 0; index < 121 && !result; ++index)
                if (nkcanvas_renderer_render_frame(renderer, retained_image_list, surface, &frame_info) != NKCANVAS_OK) result = 32;
            if (!result && (nkcanvas_renderer_get_stats(renderer, &restored_stats) != NKCANVAS_OK ||
                            restored_stats.gpu.images_live > 3)) result = 32;
            nkcanvas_display_list_destroy(retained_image_list);
            if (result) std::fprintf(stderr, "uploaded image cache lifetime regression\n");
            image_cache_tested = true;
        }
        nkcanvas_result render_result = NKCANVAS_OK;
        if (!result && frames == 0)
            render_result = nkcanvas_renderer_render_frame(renderer, mask_list, surface, &frame_info);
        if (!result && render_result == NKCANVAS_OK && frames == 0 && custom_effect_registered)
            render_result =
                nkcanvas_renderer_render_frame(renderer, custom_effect_list, surface, &frame_info);
        if (!result && render_result == NKCANVAS_OK && frames == 0)
            render_result =
                nkcanvas_renderer_render_frame(renderer, image_mask_list, surface, &frame_info);
        if (!result && render_result == NKCANVAS_OK && frames == 0)
            render_result =
                nkcanvas_renderer_render_frame(renderer, backdrop_list, surface, &frame_info);
        if (!result && render_result == NKCANVAS_OK && frames == 0)
            render_result =
                nkcanvas_renderer_render_frame(renderer, drop_shadow_list, surface, &frame_info);
        if (!result && render_result == NKCANVAS_OK && frames == 0)
            render_result =
                nkcanvas_renderer_render_frame(renderer, box_shadow_list, surface, &frame_info);
        const auto red_at = [&](int x, int y) {
            uint8_t pixel[4]{};
            glReadPixels(x, height - 1 - y, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
            return static_cast<int>(pixel[0]);
        };
        if (!result && render_result == NKCANVAS_OK && frames == 0) {
            render_result = nkcanvas_renderer_render_frame(renderer, box_shadow_probe_list, surface,
                                                       &frame_info);
            // Box (40,40 60x40), sigma 4: clipped inside, about half intensity
            // just outside the edge, then a monotonic Gaussian falloff.
            const int inside = red_at(70, 60);
            const int edge = red_at(39, 60);
            const int near = red_at(35, 60);
            const int far = red_at(23, 60);
            if (render_result == NKCANVAS_OK &&
                (inside > 8 || edge < 90 || edge > 140 || near >= edge || far >= near ||
                 far > 8)) {
                std::fprintf(stderr, "box-shadow probe inside=%d edge=%d near=%d far=%d\n",
                             inside, edge, near, far);
                result = 30;
            }
        }
        if (!result && render_result == NKCANVAS_OK && frames == 0) {
            render_result = nkcanvas_renderer_render_frame(renderer, drop_shadow_probe_list, surface,
                                                       &frame_info);
            // Half-transparent content (40,100 60x40), shadow offset 10 > 3 sigma.
            // The top 10px must not pick up the content's edge row as shadow.
            const int top_band = red_at(70, 104);
            const int under = red_at(70, 125);
            const int below = red_at(70, 145);
            if (render_result == NKCANVAS_OK && (top_band > 10 || under < 40 || below < 90)) {
                std::fprintf(stderr, "drop-shadow probe top=%d under=%d below=%d\n", top_band,
                             under, below);
                result = 31;
            }
        }
        if (!result && render_result == NKCANVAS_OK)
            render_result = nkcanvas_renderer_render_frame(renderer, list, surface, &frame_info);
        if (render_result != NKCANVAS_OK) {
            std::fprintf(stderr, "public render result %d: %s\n", render_result,
                         nkgpu_last_error());
            result = 7;
        } else if (frames == 0) {
            uint8_t gradient_left[4]{};
            uint8_t gradient_right[4]{};
            uint8_t image_sample[4]{};
            glReadPixels(24, height - 24, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, gradient_left);
            glReadPixels(230, height - 24, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, gradient_right);
            glReadPixels(120, height - 110, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, image_sample);
            if (gradient_left[0] <= gradient_left[2] || gradient_right[2] <= gradient_right[0] ||
                image_sample[2] <= image_sample[1])
                result = 11;
        }
        if (!result) {
            nkcanvas_text_metrics current_metrics{};
            nkcanvas_text_position current_position{};
            nkcanvas_text_caret current_caret{};
            std::array<uint8_t, sizeof(nkcanvas_text_rect) * 8> current_selection{};
            uint32_t current_selection_bytes = static_cast<uint32_t>(current_selection.size());
            if (nkcanvas_text_layout_measure(scale_text, &current_metrics) != NKCANVAS_OK ||
                nkcanvas_text_layout_hit_test(scale_text, 5.0f, 8.0f, &current_position) != NKCANVAS_OK ||
                nkcanvas_text_layout_caret(scale_text, current_position, &current_caret) != NKCANVAS_OK ||
                nkcanvas_text_layout_get_selection_rects(scale_text, stable_start, stable_end,
                                                     current_selection.data(),
                                                     &current_selection_bytes) != NKCANVAS_OK ||
                current_metrics.width != stable_metrics.width ||
                current_metrics.height != stable_metrics.height ||
                current_position.offset != stable_start.offset ||
                current_position.affinity != stable_start.affinity ||
                std::abs(current_caret.x - stable_caret.x) > 0.001f ||
                std::abs(current_caret.y - stable_caret.y) > 0.001f ||
                std::abs(current_caret.ascender - stable_caret.ascender) > 0.001f ||
                std::abs(current_caret.descender - stable_caret.descender) > 0.001f ||
                current_selection_bytes != stable_selection_bytes ||
                std::memcmp(current_selection.data(), stable_selection.data(),
                            stable_selection_bytes) != 0)
                result = 22;
        }
        if (!result && stress_mode && frames % 9 == 0) {
            nkgpu_renderer gpu_renderer{};
            nkgpu_image color_image{};
            nkgpu_image depth_image{};
            nk_graphics_image sampled{};
            nk_graphics_image_info info{};
            info.struct_size = sizeof(info);
            const uint32_t size = 8u + (next_stress_random() & 0x0Fu);
            bool retained = false;
            bool cycle_ok = nkgpu_renderer_create(surface, &gpu_renderer) == NKGPU_OK;
            nkgpu_image_desc color_desc{};
            color_desc.struct_size = sizeof(color_desc);
            color_desc.width = size;
            color_desc.height = size;
            color_desc.format = NKGPU_IMAGEFORMAT_RGBA8;
            color_desc.usage = NKGPU_IMAGE_SAMPLED | NKGPU_IMAGE_RENDER_TARGET;
            if (cycle_ok)
                cycle_ok = nkgpu_image_create_desc(gpu_renderer, &color_desc, &color_image) ==
                           NKGPU_OK;
            if (cycle_ok && (frames & 1u)) {
                nkgpu_image_desc depth_desc{};
                depth_desc.struct_size = sizeof(depth_desc);
                depth_desc.width = size;
                depth_desc.height = size;
                depth_desc.format = NKGPU_IMAGEFORMAT_DEPTH24_STENCIL8;
                depth_desc.usage = NKGPU_IMAGE_DEPTH_STENCIL;
                cycle_ok = nkgpu_image_create_desc(gpu_renderer, &depth_desc, &depth_image) ==
                           NKGPU_OK;
            }
            if (cycle_ok) {
                cycle_ok = nkgpu_frame_begin(gpu_renderer) == NKGPU_OK;
                nkgpu_render_pass_desc pass{};
                pass.struct_size = sizeof(pass);
                pass.color_count = 1;
                pass.colors[0].image = color_image;
                pass.colors[0].action.load_action = NKGPU_LOADACTION_CLEAR;
                pass.colors[0].action.store_action = NKGPU_STOREACTION_STORE;
                pass.colors[0].action.clear_color = {0.0f, 0.0f, 0.0f, 1.0f};
                if (depth_image.id) {
                    pass.depth_stencil = depth_image;
                    pass.depth_stencil_action.load_action = NKGPU_LOADACTION_CLEAR;
                    pass.depth_stencil_action.store_action = NKGPU_STOREACTION_STORE;
                    pass.depth_stencil_action.clear_depth = 1.0f;
                }
                if (cycle_ok)
                    cycle_ok = nkgpu_begin_render_pass(gpu_renderer, &pass) == NKGPU_OK;
                if (cycle_ok)
                    cycle_ok = nkgpu_end_pass(gpu_renderer) == NKGPU_OK;
                if (cycle_ok)
                    cycle_ok = nkgpu_end_frame(gpu_renderer) == NKGPU_OK;
            }
            if (cycle_ok)
                cycle_ok = nkgpu_image_get_graphics_image(gpu_renderer, color_image, &sampled) ==
                           NKGPU_OK;
            if (cycle_ok) {
                cycle_ok = nk_graphics_image_retain(sampled) == NK_OK;
                retained = cycle_ok;
            }
            if (cycle_ok) {
                cycle_ok = nkgpu_image_destroy(gpu_renderer, color_image) == NKGPU_OK;
                if (cycle_ok)
                    color_image = {};
            }
            if (cycle_ok && depth_image.id) {
                cycle_ok = nkgpu_image_destroy(gpu_renderer, depth_image) == NKGPU_OK;
                if (cycle_ok)
                    depth_image = {};
            }
            if (cycle_ok)
                cycle_ok = nk_graphics_image_get_info(sampled, &info) == NK_OK &&
                           info.width == size && info.height == size;
            if (retained) {
                cycle_ok = nk_graphics_image_release(sampled) == NK_OK && cycle_ok;
                retained = false;
            }
            if (gpu_renderer.id) {
                if (nkgpu_renderer_destroy(gpu_renderer) == NKGPU_OK)
                    gpu_renderer = {};
                else
                    cycle_ok = false;
            }
            if (!cycle_ok) {
                if (retained)
                    nk_graphics_image_release(sampled);
                if (color_image.id && gpu_renderer.id)
                    nkgpu_image_destroy(gpu_renderer, color_image);
                if (depth_image.id && gpu_renderer.id)
                    nkgpu_image_destroy(gpu_renderer, depth_image);
                if (gpu_renderer.id) {
                    nkgpu_end_pass(gpu_renderer);
                    nkgpu_end_frame(gpu_renderer);
                    nkgpu_renderer_destroy(gpu_renderer);
                }
                result = 19;
            }
        }
        if (!result && stress_mode && frames > 0 && frames % 40 == 0) {
            const int32_t requested_width = frames % 80 == 0 ? 256 : 288;
            const int32_t requested_height = frames % 80 == 0 ? 192 : 216;
            if (nk_surface_set_bounds(surface, 0, 0, requested_width, requested_height) != NK_OK)
                result = 20;
        }
        if (!result && frames == frame_limit - 3)
            nkgpu_test_lose_all_after_frames(1);
        if (!result && stress_mode && (frames + 1) % 30 == 0) {
            nkcanvas_renderer_stats snapshot{};
            if (nkcanvas_renderer_get_stats(renderer, &snapshot) != NKCANVAS_OK) {
                result = 23;
            } else {
                resource_highwater[0] =
                    std::max<uint64_t>(resource_highwater[0], snapshot.gpu.buffers_live);
                resource_highwater[1] =
                    std::max<uint64_t>(resource_highwater[1], snapshot.gpu.images_live);
                resource_highwater[2] =
                    std::max<uint64_t>(resource_highwater[2], snapshot.gpu.render_targets_live);
                resource_highwater[3] =
                    std::max<uint64_t>(resource_highwater[3], snapshot.gpu.buffer_bytes);
                resource_highwater[4] =
                    std::max<uint64_t>(resource_highwater[4], snapshot.gpu.image_bytes);
                resource_highwater[5] =
                    std::max<uint64_t>(resource_highwater[5], snapshot.gpu.render_target_bytes);
            }
        }
        ++frames;
    }
    if (!result && frames != frame_limit)
        result = 8;
    if (!result) {
        auto read_text_bounds = [&]() {
            PixelBounds bounds;
            std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4);
            glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    const size_t offset = (static_cast<size_t>(y) * width + x) * 4;
                    if (pixels[offset] < 80 || pixels[offset + 1] < 80 || pixels[offset + 2] < 80)
                        continue;
                    if (bounds.max_x < bounds.min_x) {
                        bounds.min_x = x;
                        bounds.min_y = y;
                    } else {
                        bounds.min_x = std::min(bounds.min_x, x);
                        bounds.min_y = std::min(bounds.min_y, y);
                    }
                    bounds.max_x = std::max(bounds.max_x, x);
                    bounds.max_y = std::max(bounds.max_y, y);
                }
            }
            return bounds;
        };
        auto render_scale_frame = [&](float pixel_scale, PixelBounds &bounds) {
            const nkcanvas_frame_info frame_info{
                sizeof(frame_info), width / pixel_scale, height / pixel_scale, width, height,
                pixel_scale};
            if (nkcanvas_renderer_render_frame(renderer, scale_list, surface, &frame_info) != NKCANVAS_OK)
                return false;
            bounds = read_text_bounds();
            return true;
        };
        PixelBounds native_bounds;
        PixelBounds scaled_bounds;
        if (!render_scale_frame(1.0f, native_bounds) || !render_scale_frame(2.0f, scaled_bounds) ||
            native_bounds.width() < 10 || native_bounds.height() < 5 ||
            scaled_bounds.width() < native_bounds.width() * 1.5f ||
            scaled_bounds.height() < native_bounds.height() * 1.5f)
            result = 17;
    }
    if (!result) {
        // Zooming a glyph to 17.5 device pixels must produce the same pixels
        // as rasterizing it directly at 17.5px, without a rounded bitmap resize.
        const auto render_glyph = [&](float font_size, float zoom,
                                      std::vector<uint8_t> &pixels,
                                      const std::array<float, 4> &linear = {1, 0, 0, 1},
                                      float shift = 0.0f, const char *text = "H") {
            nkcanvas_resource glyph{};
            nkcanvas_display_list glyph_list{};
            bool ok = nkcanvas_text_layout_create(fonts, text, 400.0f, font_size, &glyph) == NKCANVAS_OK &&
                      nkcanvas_display_list_create(&glyph_list) == NKCANVAS_OK;
            std::vector<uint8_t> glyph_commands;
            append(glyph_commands, nkcanvas_transform_command{
                {NKCANVAS_COMMAND_SET_TRANSFORM, NKCANVAS_COMMAND_VERSION, sizeof(nkcanvas_transform_command)},
                {linear[0], linear[1], linear[2], linear[3], (32.0f + shift) / zoom,
                 (32.0f + shift) / zoom}});
            append(glyph_commands, nkcanvas_draw_rect_command{
                {NKCANVAS_COMMAND_DRAW_TEXT_LAYOUT, NKCANVAS_COMMAND_VERSION, sizeof(nkcanvas_draw_rect_command)},
                glyph, 0, 0, 0, 0});
            const nkcanvas_frame_info info{sizeof(info), width / zoom, height / zoom, width, height, zoom};
            if (ok)
                ok = nkcanvas_display_list_submit(glyph_list, glyph_commands.data(), glyph_commands.size()) == NKCANVAS_OK &&
                     nkcanvas_renderer_render_frame(renderer, glyph_list, surface, &info) == NKCANVAS_OK;
            if (ok) {
                pixels.resize(static_cast<size_t>(width) * height * 4);
                glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
            }
            nkcanvas_display_list_destroy(glyph_list);
            nkcanvas_resource_destroy(glyph);
            return ok;
        };
        std::vector<uint8_t> zoomed, native;
        if (!render_glyph(14.0f, 1.25f, zoomed) || !render_glyph(17.5f, 1.0f, native) ||
            zoomed != native) {
            std::fprintf(stderr, "fractional zoom differs from native-size glyph raster\n");
            result = 24;
        }
        // A glyph too large to hide the rounding of the raster scale in a fixed tolerance still
        // lands on whole pixels: moving it by a part of one changes nothing.
        if (!result && (!render_glyph(60.0f, 1.1f, native) ||
                        !render_glyph(60.0f, 1.1f, zoomed, {1, 0, 0, 1}, 0.3f) || zoomed != native)) {
            std::fprintf(stderr, "large glyph at a fractional zoom is not aligned to pixels\n");
            result = 24;
        }
        // Evict the 66px glyph while its collection stays alive. Renderer page
        // counts include GPU mirrors, and the device's live images must plateau too.
        nkcanvas_renderer_stats warm{}, pressure{};
        for (int i = 0; !result && i < 20; ++i) {
            if (!render_glyph(72.0f + 8 * i, 1, zoomed, {1, 0, 0, 1}, 0, i % 2 ? "Ay" : "Bz") ||
                nkcanvas_renderer_get_stats(renderer, &pressure) != NKCANVAS_OK ||
                pressure.text.atlas_pages > 8 ||
                (i > 9 && pressure.gpu.images_live > warm.gpu.images_live)) {
                std::fprintf(stderr, "glyph atlas churn leaked pages or images at step %d\n", i);
                result = 33;
            }
            if (i == 9) warm = pressure;
        }
        nkcanvas_renderer_stats replay{};
        if (!result && (!render_glyph(60.0f, 1.1f, zoomed) || zoomed != native ||
                        nkcanvas_renderer_get_stats(renderer, &replay) != NKCANVAS_OK ||
                        replay.text.atlas_rebuilds <= pressure.text.atlas_rebuilds)) {
            std::fprintf(stderr, "evicted glyph was not rebuilt with identical pixels\n");
            result = 33;
        }
        // Rotation and nonuniform transforms must preserve raster resolution
        // and interpolate scaled geometry, even when workbench zoom is 100%.
        for (const auto &linear : {std::array<float, 4>{0, 2, -2, 0},
                                  std::array<float, 4>{2, 0, 0, 1}}) {
            if (result) break;
            auto native_linear = linear;
            for (float &component : native_linear) component *= 0.5f;
            if (!render_glyph(14.0f, 1.0f, zoomed, linear) ||
                !render_glyph(28.0f, 1.0f, native, native_linear) || zoomed != native) {
                std::fprintf(stderr, "transformed glyph differs from native-density raster\n");
                result = 25;
            }
        }
    }
    if (!result) {
        // Fractional origins and zoom must give every side the same coverage.
        // Half-transparent corners must receive exactly one application of paint.
        nkcanvas_display_list border_list{};
        if (nkcanvas_display_list_create(&border_list) != NKCANVAS_OK) result = 26;
        for (float zoom : {0.9f, 1.0f, 1.1f, 1.25f, 1.5f, 2.0f}) {
            for (float direction : {1.0f, -1.0f}) {
                if (result) break;
                std::vector<uint8_t> commands;
                append(commands, nkcanvas_transform_command{
                    {NKCANVAS_COMMAND_SET_TRANSFORM, NKCANVAS_COMMAND_VERSION, sizeof(nkcanvas_transform_command)},
                    {direction, 0, 0, direction,
                     direction > 0 ? 8.2f : 58.6f, direction > 0 ? 8.3f : 40.9f}});
                append(commands, nkcanvas_draw_rect_border_command{
                    {NKCANVAS_COMMAND_DRAW_RECT_BORDER, NKCANVAS_COMMAND_VERSION,
                     sizeof(nkcanvas_draw_rect_border_command)},
                    0, 0, 50.4f, 32.6f, 1.0f, {1, 1, 1, 0.5f}});
                const nkcanvas_frame_info info{sizeof(info), width / zoom, height / zoom,
                                          width, height, zoom};
                if (nkcanvas_display_list_submit(border_list, commands.data(), commands.size()) != NKCANVAS_OK ||
                    nkcanvas_renderer_render_frame(renderer, border_list, surface, &info) != NKCANVAS_OK) {
                    result = 26;
                    break;
                }
                std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4);
                glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
                const auto red = [&](int x, int y) {
                    return pixels[(static_cast<size_t>(height - 1 - y) * width + x) * 4];
                };
                const int left = static_cast<int>(std::ceil(8.2f * zoom));
                const int right = static_cast<int>(std::floor(58.6f * zoom));
                const int top = static_cast<int>(std::ceil(8.3f * zoom));
                const int bottom = static_cast<int>(std::floor(40.9f * zoom));
                const int middle_x = (left + right) / 2, middle_y = (top + bottom) / 2;
                const int background = red(0, 0);
                const int expected = (255 + background) / 2;
                const int value = red(left, middle_y);
                if (std::abs(value - expected) > 1 || red(right - 1, middle_y) != value ||
                    red(middle_x, top) != value || red(middle_x, bottom - 1) != value ||
                    red(left, top) != value || red(right - 1, bottom - 1) != value ||
                    red(middle_x, middle_y) != background) {
                    std::fprintf(stderr, "uneven border coverage at zoom %.2f, direction %.0f\n",
                                 zoom, direction);
                    result = 26;
                }
            }
        }
        if (!result) {
            // A skewed ring must preserve its hollow interior and vector coverage.
            std::vector<uint8_t> commands;
            append(commands, nkcanvas_transform_command{
                {NKCANVAS_COMMAND_SET_TRANSFORM, NKCANVAS_COMMAND_VERSION, sizeof(nkcanvas_transform_command)},
                {0.8f, 0.6f, -0.3f, 1.2f, 64, 32}});
            append(commands, nkcanvas_draw_rect_border_command{
                {NKCANVAS_COMMAND_DRAW_RECT_BORDER, NKCANVAS_COMMAND_VERSION,
                 sizeof(nkcanvas_draw_rect_border_command)},
                0, 0, 50.4f, 32.6f, 2.0f, {1, 1, 1, 0.5f}});
            const nkcanvas_frame_info info{sizeof(info), static_cast<float>(width),
                                      static_cast<float>(height), width, height, 1};
            if (nkcanvas_display_list_submit(border_list, commands.data(), commands.size()) != NKCANVAS_OK ||
                nkcanvas_renderer_render_frame(renderer, border_list, surface, &info) != NKCANVAS_OK) {
                result = 27;
            } else {
                std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4);
                glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
                const uint8_t background = pixels[0];
                size_t painted = 0;
                for (size_t i = 0; i < pixels.size(); i += 4)
                    if (pixels[i] > background) ++painted;
                const size_t center = (static_cast<size_t>(height - 1 - 66) * width + 79) * 4;
                if (painted < 80 || pixels[center] != background) result = 27;
            }
        }
        nkcanvas_display_list_destroy(border_list);
    }
    nkcanvas_renderer_stats stats{};
    if (!result &&
        (nkcanvas_renderer_get_stats(renderer, &stats) != NKCANVAS_OK ||
         stats.struct_size != sizeof(stats) || stats.paths.preparations < 8 ||
         stats.paths.preparations != stats.paths.cache.misses || stats.paths.cache.hits == 0 ||
         stats.paths.vertices_generated == 0 || stats.paths.geometry_bytes_allocated == 0 ||
         stats.paths.cache.bytes == 0 || stats.paths.tessellation_ns == 0 ||
         stats.gpu.frames < frames || stats.gpu.device_losses == 0 || stats.text.atlas_pages == 0 ||
         stats.text.atlas_pages > 32 || stats.text.atlas_bytes == 0 ||
         stats.text.atlas_bytes > 64u * 1024u * 1024u || stats.text.atlas_scale_generation < 4 ||
         stats.text.glyph_uploads == 0 || stats.text.glyphs_rasterized == 0 || stats.text.atlas_rebuilds == 0 ||
         stats.text.atlas_dirty_upload_bytes == 0 || stats.compositor.display_list_count < frames ||
         stats.compositor.display_list_bytes == 0 || stats.compositor.render_plan_commands == 0 ||
         stats.compositor.effect_passes == 0 || stats.compositor.mask_passes == 0 || stats.compositor.backdrop_passes == 0 ||
         stats.compositor.isolated_layers == 0 || stats.compositor.bounded_layers == 0 ||
         stats.text.layout_cache_misses == 0 || stats.compositor.transient_target_pool.hits == 0 ||
         stats.compositor.transient_target_pool.misses == 0 || stats.compositor.transient_target_pool.entries > 4 ||
         stats.compositor.transient_target_pool.bytes > 64u * 1024u * 1024u || stats.compositor.effect_cache.hits == 0 ||
         stats.compositor.effect_cache.misses == 0 || stats.compositor.effect_cache.entries > 16 ||
         stats.compositor.effect_cache.bytes > 64u * 1024u * 1024u ||
         (stress_mode &&
          (stats.gpu.frames < 120 || stats.gpu.buffers_live > 16 || stats.gpu.images_live > 64 ||
           stats.gpu.render_targets_live > 24 || stats.gpu.buffer_bytes > 64u * 1024u * 1024u ||
           resource_highwater[0] > 16 || resource_highwater[1] > 64 || resource_highwater[2] > 48 ||
           resource_highwater[3] > 64u * 1024u * 1024u ||
           resource_highwater[4] > 64u * 1024u * 1024u ||
           resource_highwater[5] > 64u * 1024u * 1024u))))
        result = 16;
    if (result == 16)
        std::fprintf(stderr,
                     "stats: paths=%llu misses=%llu hits=%llu frames=%llu losses=%llu "
                     "atlas=%llu/%llu generation=%llu glyphs=%llu/%llu rebuilds=%llu "
                     "dirty=%llu lists=%llu bytes=%llu plans=%llu layouts=%llu "
                     "buffers=%llu images=%llu targets=%llu pool=%llu/%llu/%llu "
                     "effects=%llu/%llu/%llu/%llu highwater=%llu/%llu/%llu/%llu/%llu/%llu\n",
                     static_cast<unsigned long long>(stats.paths.preparations),
                     static_cast<unsigned long long>(stats.paths.cache.misses),
                     static_cast<unsigned long long>(stats.paths.cache.hits),
                     static_cast<unsigned long long>(stats.gpu.frames),
                     static_cast<unsigned long long>(stats.gpu.device_losses),
                     static_cast<unsigned long long>(stats.text.atlas_pages),
                     static_cast<unsigned long long>(stats.text.atlas_bytes),
                     static_cast<unsigned long long>(stats.text.atlas_scale_generation),
                     static_cast<unsigned long long>(stats.text.glyph_uploads),
                     static_cast<unsigned long long>(stats.text.glyphs_rasterized),
                     static_cast<unsigned long long>(stats.text.atlas_rebuilds),
                     static_cast<unsigned long long>(stats.text.atlas_dirty_upload_bytes),
                     static_cast<unsigned long long>(stats.compositor.display_list_count),
                     static_cast<unsigned long long>(stats.compositor.display_list_bytes),
                     static_cast<unsigned long long>(stats.compositor.render_plan_commands),
                     static_cast<unsigned long long>(stats.text.layout_cache_misses),
                     static_cast<unsigned long long>(stats.gpu.buffers_live),
                     static_cast<unsigned long long>(stats.gpu.images_live),
                     static_cast<unsigned long long>(stats.gpu.render_targets_live),
                     static_cast<unsigned long long>(stats.compositor.transient_target_pool.hits),
                     static_cast<unsigned long long>(stats.compositor.transient_target_pool.misses),
                     static_cast<unsigned long long>(stats.compositor.transient_target_pool.entries),
                     static_cast<unsigned long long>(stats.compositor.effect_cache.hits),
                     static_cast<unsigned long long>(stats.compositor.effect_cache.misses),
                     static_cast<unsigned long long>(stats.compositor.effect_cache.entries),
                     static_cast<unsigned long long>(stats.compositor.effect_cache.bytes),
                     static_cast<unsigned long long>(resource_highwater[0]),
                     static_cast<unsigned long long>(resource_highwater[1]),
                     static_cast<unsigned long long>(resource_highwater[2]),
                     static_cast<unsigned long long>(resource_highwater[3]),
                     static_cast<unsigned long long>(resource_highwater[4]),
                     static_cast<unsigned long long>(resource_highwater[5]));
        nk_surface_make_current(surface);
    if (!result) {
        // A layout from shaping runs: a larger run makes the line taller, runs that leave a gap are
        // refused, an empty text takes one run from 0 to 0, and a layout of two styles is not
        // edited in place.
        const nkcanvas_text_style small{sizeof(small), NKCANVAS_FONT_FAMILY_DEFAULT, 18.0f, 0.0f, 400,
                                        NKCANVAS_FONT_STYLE_NORMAL};
        nkcanvas_text_style large = small;
        large.font_size = 36.0f;
        const nkcanvas_paragraph_style paragraph{sizeof(paragraph), 0.0f, NKCANVAS_TEXT_WRAP_NONE,
                                                 NKCANVAS_TEXT_ALIGN_START, NKCANVAS_TEXT_DIRECTION_AUTO};
        const nkcanvas_text_run one[] = {{0, 9, small}};
        const nkcanvas_text_run two[] = {{0, 4, small}, {4, 9, large}};
        const nkcanvas_text_run gap[] = {{0, 4, small}, {5, 9, large}};
        const nkcanvas_text_run empty[] = {{0, 0, small}};
        nkcanvas_resource runs_text{};
        nkcanvas_text_metrics plain{sizeof(plain)}, mixed{sizeof(mixed)};
        if (nkcanvas_text_layout_create_runs(fonts, "Two sizes", 400.0f, one, 1, &paragraph,
                                             &runs_text) != NKCANVAS_OK ||
            nkcanvas_text_layout_measure(runs_text, &plain) != NKCANVAS_OK ||
            nkcanvas_text_layout_edit(runs_text, 0, 1, "t") != NKCANVAS_OK ||
            nkcanvas_text_layout_update_runs(runs_text, "Two sizes", 400.0f, two, 2, &paragraph) !=
                NKCANVAS_OK ||
            nkcanvas_text_layout_measure(runs_text, &mixed) != NKCANVAS_OK || !(mixed.height > plain.height) ||
            nkcanvas_text_layout_edit(runs_text, 0, 1, "t") == NKCANVAS_OK ||
            nkcanvas_text_layout_update_runs(runs_text, "Two sizes", 400.0f, gap, 2, &paragraph) ==
                NKCANVAS_OK ||
            nkcanvas_text_layout_update_runs(runs_text, "", 400.0f, empty, 1, &paragraph) != NKCANVAS_OK ||
            nkcanvas_text_layout_update_runs(runs_text, "", 400.0f, one, 1, &paragraph) == NKCANVAS_OK)
            result = 33;
        nkcanvas_resource_destroy(runs_text);
    }
    if (!result) {
        // Most of this paragraph lies outside the framebuffer. Uploading all
        // of its quads overflows the fixed glyph stream even though few show.
        const std::string long_word(100000, 'a');
        nkcanvas_resource long_text{};
        nkcanvas_display_list long_list{};
        nkcanvas_text_style style{sizeof(style), NKCANVAS_FONT_FAMILY_DEFAULT, 18.0f, 0.0f, 400, NKCANVAS_FONT_STYLE_NORMAL};
        nkcanvas_paragraph_style paragraph{sizeof(paragraph), 0.0f, NKCANVAS_TEXT_WRAP_NONE,
                                       NKCANVAS_TEXT_ALIGN_START, NKCANVAS_TEXT_DIRECTION_AUTO};
        if (nkcanvas_text_layout_create_styled(fonts, long_word.c_str(), 200.0f, &style,
                                           &paragraph, &long_text) != NKCANVAS_OK ||
            nkcanvas_display_list_create(&long_list) != NKCANVAS_OK) {
            result = 25;
        } else {
            const nkcanvas_draw_rect_command draw{{NKCANVAS_COMMAND_DRAW_TEXT_LAYOUT,
                NKCANVAS_COMMAND_VERSION, sizeof(draw)}, long_text, 0.0f, 0.0f, 0.0f, 0.0f};
            const nkcanvas_frame_info frame{sizeof(frame), static_cast<float>(width),
                static_cast<float>(height), width, height, 1.0f};
            if (nkcanvas_display_list_submit(long_list, reinterpret_cast<const uint8_t*>(&draw),
                                         sizeof(draw)) != NKCANVAS_OK ||
                nkcanvas_renderer_render_frame(renderer, long_list, surface, &frame) != NKCANVAS_OK)
                result = 26;
        }
        nkcanvas_display_list_destroy(long_list);
        nkcanvas_resource_destroy(long_text);
    }
    if (!result) {
        // Scrolling a wrapped paragraph must publish the requested middle
        // visual lines, with their original positions and retained atlas.
        const std::string wrapped_word(100000, 'a');
        nkcanvas_resource wrapped_text{};
        nkcanvas_display_list wrapped_list{};
        nkcanvas_text_style style{sizeof(style), NKCANVAS_FONT_FAMILY_DEFAULT, 18.0f, 0.0f, 400, NKCANVAS_FONT_STYLE_NORMAL};
        nkcanvas_paragraph_style paragraph{sizeof(paragraph), 0.0f, NKCANVAS_TEXT_WRAP_WORD_CHARACTER,
                                       NKCANVAS_TEXT_ALIGN_START, NKCANVAS_TEXT_DIRECTION_AUTO};
        if (nkcanvas_text_layout_create_styled(fonts, wrapped_word.c_str(), 200.0f, &style,
                                           &paragraph, &wrapped_text) != NKCANVAS_OK ||
            nkcanvas_display_list_create(&wrapped_list) != NKCANVAS_OK) {
            result = 27;
        } else {
            const nkcanvas_frame_info frame{sizeof(frame), static_cast<float>(width),
                static_cast<float>(height), width, height, 1.0f};
            for (float y : {0.0f, -5000.0f}) {
                const nkcanvas_draw_rect_command draw{{NKCANVAS_COMMAND_DRAW_TEXT_LAYOUT,
                    NKCANVAS_COMMAND_VERSION, sizeof(draw)}, wrapped_text, 0.0f, y, 0.0f, 0.0f};
                if (nkcanvas_display_list_submit(wrapped_list,
                        reinterpret_cast<const uint8_t*>(&draw), sizeof(draw)) != NKCANVAS_OK ||
                    nkcanvas_renderer_render_frame(renderer, wrapped_list, surface, &frame) != NKCANVAS_OK) {
                    result = 28;
                    break;
                }
                std::vector<uint8_t> pixels(static_cast<size_t>(width) * height * 4);
                glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
                size_t bright = 0;
                for (size_t index = 0; index < pixels.size(); index += 4)
                    bright += pixels[index] > 80 && pixels[index + 1] > 80 && pixels[index + 2] > 80;
                if (bright < 100) {
                    result = 29;
                    break;
                }
            }
        }
        nkcanvas_display_list_destroy(wrapped_list);
        nkcanvas_resource_destroy(wrapped_text);
    }
    if (!result) {
        // In-place glyph atlas growth (256x256 -> >=512x256) must draw identical pixels for text
        // prepared against the initial page size, because texel UVs are normalized by the live
        // texture dimensions in the glyph shader.
        nkcanvas_resource grow_fonts{}, small_text{}, grow_text{};
        nkcanvas_display_list small_list{}, grow_list{};
        if (nkcanvas_font_collection_create(&grow_fonts) != NKCANVAS_OK ||
            nkcanvas_font_collection_add(grow_fonts, NKCANVAS_TEST_FONT_PATH,
                                         NKCANVAS_FONT_FAMILY_DEFAULT) != NKCANVAS_OK ||
            nkcanvas_text_layout_create(grow_fonts, "Atlas UV", 200.0f, 18.0f,
                                        &small_text) != NKCANVAS_OK ||
            nkcanvas_display_list_create(&small_list) != NKCANVAS_OK ||
            nkcanvas_display_list_create(&grow_list) != NKCANVAS_OK) {
            result = 30;
        } else {
            const nkcanvas_frame_info frame{sizeof(frame), static_cast<float>(width),
                                            static_cast<float>(height), width, height, 1.0f};
            const nkcanvas_draw_rect_command draw_small{
                {NKCANVAS_COMMAND_DRAW_TEXT_LAYOUT, NKCANVAS_COMMAND_VERSION, sizeof(draw_small)},
                small_text, 16.0f, 24.0f, 0.0f, 0.0f};
            std::vector<uint8_t> before_pixels(static_cast<size_t>(width) * height * 4);
            std::vector<uint8_t> after_pixels(static_cast<size_t>(width) * height * 4);
            if (nkcanvas_display_list_submit(small_list,
                                             reinterpret_cast<const uint8_t *>(&draw_small),
                                             sizeof(draw_small)) != NKCANVAS_OK ||
                nkcanvas_renderer_render_frame(renderer, small_list, surface, &frame) !=
                    NKCANVAS_OK) {
                result = 31;
            } else {
                glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, before_pixels.data());
                static constexpr char kExpandGlyphs[] =
                    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!@#$%^&*()-_=+[]{}|;:',.<>?/";
                for (const float size : {20.0f, 24.0f, 28.0f, 32.0f}) {
                    if (nkcanvas_text_layout_create(grow_fonts, kExpandGlyphs, 2000.0f, size,
                                                    &grow_text) != NKCANVAS_OK) {
                        result = 32;
                        break;
                    }
                    const nkcanvas_draw_rect_command draw_grow{
                        {NKCANVAS_COMMAND_DRAW_TEXT_LAYOUT, NKCANVAS_COMMAND_VERSION,
                         sizeof(draw_grow)},
                        grow_text, 0.0f, 0.0f, 0.0f, 0.0f};
                    if (nkcanvas_display_list_submit(grow_list,
                                                     reinterpret_cast<const uint8_t *>(&draw_grow),
                                                     sizeof(draw_grow)) != NKCANVAS_OK ||
                        nkcanvas_renderer_render_frame(renderer, grow_list, surface, &frame) !=
                            NKCANVAS_OK) {
                        result = 32;
                        break;
                    }
                    nkcanvas_resource_destroy(grow_text);
                    grow_text = {};
                }
                if (!result) {
                    if (nkcanvas_renderer_render_frame(renderer, small_list, surface, &frame) !=
                        NKCANVAS_OK) {
                        result = 33;
                    } else {
                        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE,
                                     after_pixels.data());
                        size_t bright = 0;
                        for (size_t index = 0; index < before_pixels.size(); index += 4)
                            bright += before_pixels[index] > 80 && before_pixels[index + 1] > 80 &&
                                      before_pixels[index + 2] > 80;
                        if (bright < 10 || before_pixels != after_pixels)
                            result = 34;
                    }
                }
                // Evicting/rebuilding a cold band via high-size churn must still restore identical pixels.
                if (!result) {
                    for (int size = 56; size <= 224; size += 8) {
                        if (nkcanvas_text_layout_create(grow_fonts, size % 16 ? "AW" : "Bg", 600.0f,
                                                        static_cast<float>(size),
                                                        &grow_text) != NKCANVAS_OK) {
                            result = 35;
                            break;
                        }
                        const nkcanvas_draw_rect_command draw_grow{
                            {NKCANVAS_COMMAND_DRAW_TEXT_LAYOUT, NKCANVAS_COMMAND_VERSION,
                             sizeof(draw_grow)},
                            grow_text, 0.0f, 0.0f, 0.0f, 0.0f};
                        if (nkcanvas_display_list_submit(
                                grow_list, reinterpret_cast<const uint8_t *>(&draw_grow),
                                sizeof(draw_grow)) != NKCANVAS_OK ||
                            nkcanvas_renderer_render_frame(renderer, grow_list, surface, &frame) !=
                                NKCANVAS_OK) {
                            result = 35;
                            break;
                        }
                        nkcanvas_resource_destroy(grow_text);
                        grow_text = {};
                    }
                    if (!result &&
                        nkcanvas_renderer_render_frame(renderer, small_list, surface, &frame) !=
                            NKCANVAS_OK) {
                        result = 36;
                    } else if (!result) {
                        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE,
                                     after_pixels.data());
                        if (before_pixels != after_pixels)
                            result = 37;
                    }
                }
            }
        }
        if (grow_text.id)
            nkcanvas_resource_destroy(grow_text);
        if (grow_list.id)
            nkcanvas_display_list_destroy(grow_list);
        if (small_list.id)
            nkcanvas_display_list_destroy(small_list);
        if (small_text.id)
            nkcanvas_resource_destroy(small_text);
        if (grow_fonts.id)
            nkcanvas_resource_destroy(grow_fonts);
    }
    if (nkcanvas_renderer_destroy(renderer) != NKCANVAS_OK)
        result = 9;
    else if (nkcanvas_renderer_destroy(renderer) != NKCANVAS_ERROR_INVALID_HANDLE)
        result = 12;
    else if (nkcanvas_renderer_create(&renderer) != NKCANVAS_OK)
        result = 13;
    else if (nkcanvas_renderer_render(renderer, list, surface) != NKCANVAS_OK)
        result = 14;
    else if (nkcanvas_renderer_destroy(renderer) != NKCANVAS_OK)
        result = 15;
    nkcanvas_display_list_destroy(scale_list);
    nkcanvas_display_list_destroy(drop_shadow_list);
    nkcanvas_display_list_destroy(mask_list);
    nkcanvas_display_list_destroy(image_mask_list);
    nkcanvas_display_list_destroy(backdrop_list);
    nkcanvas_display_list_destroy(custom_effect_list);
    nkcanvas_display_list_destroy(box_shadow_list);
    nkcanvas_display_list_destroy(box_shadow_probe_list);
    nkcanvas_display_list_destroy(drop_shadow_probe_list);
    nkcanvas_display_list_destroy(list);
    nkcanvas_resource_destroy(text);
    nkcanvas_resource_destroy(scale_text);
    nkcanvas_resource_destroy(text);
    nkcanvas_resource_destroy(fonts);
    nkcanvas_resource_destroy(image);
    nkcanvas_resource_destroy(paint);
    nkcanvas_resource_destroy(path);
    return result;
}

int main(int argc, char **argv) {
    const bool stress_mode = argc > 1 && std::strcmp(argv[1], "--stress") == 0;
    nk_init_options init{};
    init.struct_size = sizeof(init);
    init.api_version = NK_API_VERSION;
    /* These cases draw on the init thread, outside the frame path: GTK's UI thread. Elsewhere frames
       render on the backend's own thread. */
#if defined(__linux__) && !defined(__ANDROID__)
    init.render_thread = NK_RENDER_THREAD_UI;
#endif
    if (nk_init(&init) != NK_OK)
        return 1;
    nk_window_options window_options{};
    window_options.struct_size = sizeof(window_options);
    window_options.width = 256;
    window_options.height = 192;
    window_options.title = "NativeKit public UI renderer";
    nk_window window = 0;
    if (nk_window_create(&window_options, &window) != NK_OK)
        return 2;
    nk_surface_options surface_options{};
    surface_options.struct_size = sizeof(surface_options);
    surface_options.api = nkgpu_default_graphics_api();
    surface_options.flags = NK_SURFACE_STENCIL;
    if (surface_options.api == NK_GRAPHICS_OPENGL)
        surface_options.flags |= NK_SURFACE_FORWARD_COMPATIBLE;
    surface_options.major_version = 3;
    if (surface_options.api == NK_GRAPHICS_OPENGL)
        surface_options.minor_version = 3;
    surface_options.width = window_options.width;
    surface_options.height = window_options.height;
    nk_surface surface = 0;
    if (nk_surface_create(window, &surface_options, &surface) != NK_OK)
        return 3;

    const int result = with_surface_frame(window, surface, window_options.width, window_options.height,
        [&](int width, int height) { return run_renderer_tests(surface, surface_options.api, stress_mode, width, height); });
    nk_surface_destroy(surface);
    nk_window_destroy(window);
    nk_shutdown();
    return result;
}
