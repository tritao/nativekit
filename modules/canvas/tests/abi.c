#include "nativekit_canvas.h"
#include "nativekit_canvas_builder.h"

#include <string.h>

#ifndef NKCANVAS_TEST_FONT_PATH
#error NKCANVAS_TEST_FONT_PATH is required
#endif

int main(void) {
    if (nkcanvas_api_version() != NKCANVAS_API_VERSION)
        return 1;
    nkcanvas_display_list list = {0};
    if (nkcanvas_display_list_create(&list) != NKCANVAS_OK || !list.id)
        return 2;
    const nkcanvas_path_element path_elements[] = {
        {NKCANVAS_PATH_MOVE_TO, {0.0f, 0.0f}},
        {NKCANVAS_PATH_LINE_TO, {32.0f, 0.0f}},
        {NKCANVAS_PATH_LINE_TO, {16.0f, 32.0f}},
        {NKCANVAS_PATH_CLOSE, {0.0f}},
    };
    nkcanvas_resource path = {0};
    nkcanvas_resource paint = {0};
    nkcanvas_resource gradient = {0};
    nkcanvas_resource image = {0};
    const uint8_t pixels[] = {255, 0, 0, 255};
    const nkcanvas_gradient_stop gradient_stops[] = {
        {0.0f, {1.0f, 0.0f, 0.0f, 1.0f}},
        {0.5f, {0.0f, 1.0f, 0.0f, 1.0f}},
        {1.0f, {0.0f, 0.0f, 1.0f, 1.0f}},
    };
    if (nkcanvas_path_create(path_elements, 4, &path) != NKCANVAS_OK ||
        nkcanvas_paint_create_solid((nkcanvas_color){1.0f, 0.0f, 0.0f, 1.0f}, &paint) != NKCANVAS_OK ||
        nkcanvas_paint_create_linear_gradient(0.0f, 0.0f, 32.0f, 0.0f, gradient_stops,
                                          sizeof(gradient_stops) / sizeof(gradient_stops[0]),
                                          &gradient) != NKCANVAS_OK ||
        nkcanvas_image_create(1, 1, NKCANVAS_IMAGE_RGBA8, pixels, sizeof(pixels), &image) != NKCANVAS_OK)
        return 2;
    nkcanvas_gradient_stop invalid_stops[] = {gradient_stops[1], gradient_stops[0]};
    if (nkcanvas_paint_create_linear_gradient(0.0f, 0.0f, 32.0f, 0.0f, invalid_stops, 2, &image) !=
            NKCANVAS_ERROR_INVALID_ARGUMENT ||
        nkcanvas_paint_create_linear_gradient(0.0f, 0.0f, 32.0f, 0.0f, gradient_stops, 1, &image) !=
            NKCANVAS_ERROR_INVALID_ARGUMENT ||
        nkcanvas_paint_create_linear_gradient(0.0f, 0.0f, 0.0f, 0.0f, gradient_stops, 3, &image) !=
            NKCANVAS_ERROR_INVALID_ARGUMENT)
        return 2;
    nkcanvas_builder builder;
    nkcanvas_builder_init(&builder);
    if (!nkcanvas_builder_draw_path(&builder, path) ||
        !nkcanvas_builder_stroke_path(&builder, path, 4.0f, NKCANVAS_PATH_LINE_CAP_ROUND,
                                      NKCANVAS_PATH_LINE_JOIN_MITER, 10.0f) ||
        !nkcanvas_builder_begin_layer(&builder, 0.5f, NKCANVAS_COMPOSITE_SOURCE_OVER,
                                      NKCANVAS_LAYER_ISOLATED | NKCANVAS_LAYER_HAS_BOUNDS,
                                      4.0f, 8.0f, 32.0f, 24.0f, NULL, 0, NULL, 0, NULL) ||
        !nkcanvas_builder_end_layer(&builder)) {
        nkcanvas_builder_destroy(&builder);
        return 3;
    }
    if (nkcanvas_builder_submit(&builder, list) != NKCANVAS_OK) {
        nkcanvas_builder_destroy(&builder);
        return 3;
    }
    nkcanvas_transaction_info info = {0};
    if (nkcanvas_display_list_get_info(list, &info) != NKCANVAS_OK || info.command_count != 4 ||
        info.command_bytes != builder.size) {
        nkcanvas_builder_destroy(&builder);
        return 4;
    }
    builder.data[2] = 2;
    if (nkcanvas_builder_submit(&builder, list) != NKCANVAS_ERROR_INVALID_TRANSACTION ||
        nkcanvas_display_list_get_info(list, &info) != NKCANVAS_OK || info.command_count != 4) {
        nkcanvas_builder_destroy(&builder);
        return 5;
    }
    nkcanvas_builder_destroy(&builder);
    if (nkcanvas_display_list_destroy(list) != NKCANVAS_OK ||
        nkcanvas_display_list_reset(list) != NKCANVAS_ERROR_INVALID_HANDLE)
        return 6;
    nkcanvas_resource fonts = {0};
    nkcanvas_resource layout = {0};
    nkcanvas_text_style text_style = {sizeof(text_style), NKCANVAS_FONT_FAMILY_DEFAULT, 24.0f, -0.25f, 400, NKCANVAS_FONT_STYLE_NORMAL};
    nkcanvas_paragraph_style paragraph_style = {sizeof(paragraph_style), 0.0f,
                                            NKCANVAS_TEXT_WRAP_WORD_CHARACTER, NKCANVAS_TEXT_ALIGN_CENTER,
                                            NKCANVAS_TEXT_DIRECTION_AUTO, 0, 0.0f};
    if (nkcanvas_font_collection_create(&fonts) != NKCANVAS_OK ||
        nkcanvas_font_collection_add(fonts, NKCANVAS_TEST_FONT_PATH, NKCANVAS_FONT_FAMILY_DEFAULT) != NKCANVAS_OK ||
        nkcanvas_font_collection_add(fonts, NKCANVAS_TEST_FONT_PATH, NKCANVAS_FONT_FAMILY_SERIF) != NKCANVAS_OK)
        return 7;
    /* Layout resources above slot 4095 must shape normally, including reuse. */
    nkcanvas_resource held[4100] = {{0}};
    for (unsigned index = 0; index < 4100; ++index)
        if (nkcanvas_font_collection_create(&held[index]) != NKCANVAS_OK) return 40;
    for (unsigned index = 0; index < 3; ++index) {
        nkcanvas_resource high = {0};
        nkcanvas_text_metrics high_metrics = {0};
        if (nkcanvas_text_layout_create(fonts, "high resource slot", 300, 18, &high) != NKCANVAS_OK ||
            (high.id & 0xFFFFu) <= 4095 ||
            nkcanvas_text_layout_measure(high, &high_metrics) != NKCANVAS_OK ||
            high_metrics.width <= 0 || nkcanvas_resource_destroy(high) != NKCANVAS_OK) return 41;
    }
    for (unsigned index = 0; index < 4100; ++index)
        if (nkcanvas_resource_destroy(held[index]) != NKCANVAS_OK) return 42;
    nkcanvas_resource empty_layout = {0};
    if (nkcanvas_text_layout_create_styled(fonts, NULL, 120.0f, &text_style, &paragraph_style,
                                       &empty_layout) != NKCANVAS_OK ||
        nkcanvas_text_layout_set_text(empty_layout, NULL) != NKCANVAS_OK ||
        nkcanvas_text_layout_update(empty_layout, NULL, 120.0f, &text_style, &paragraph_style) !=
            NKCANVAS_OK ||
        nkcanvas_text_layout_edit(empty_layout, 0, 0, "é") != NKCANVAS_OK ||
        nkcanvas_text_layout_edit(empty_layout, 1, 1, "🙂") != NKCANVAS_OK ||
        nkcanvas_text_layout_edit(empty_layout, 0, 1, "") != NKCANVAS_OK ||
        nkcanvas_text_layout_edit(empty_layout, 2, 3, "x") != NKCANVAS_ERROR_INVALID_ARGUMENT ||
        nkcanvas_resource_destroy(empty_layout) != NKCANVAS_OK)
        return 21;
    nkcanvas_text_style invalid_text_style = text_style;
    nkcanvas_paragraph_style invalid_paragraph_style = paragraph_style;
    invalid_text_style.family = (nkcanvas_font_family)-1;
    if (nkcanvas_text_layout_create_styled(fonts, "NativeKit مرحبا", 300.0f, &invalid_text_style,
                                       &paragraph_style, &layout) != NKCANVAS_ERROR_INVALID_ARGUMENT)
        return 12;
    invalid_text_style = text_style;
    invalid_paragraph_style.wrap = (nkcanvas_text_wrap)-1;
    if (nkcanvas_text_layout_create_styled(fonts, "NativeKit مرحبا", 300.0f, &invalid_text_style,
                                       &invalid_paragraph_style,
                                       &layout) != NKCANVAS_ERROR_INVALID_ARGUMENT)
        return 13;
    invalid_paragraph_style = paragraph_style;
    invalid_paragraph_style.alignment = (nkcanvas_text_alignment)-1;
    if (nkcanvas_text_layout_create_styled(fonts, "NativeKit مرحبا", 300.0f, &text_style,
                                       &invalid_paragraph_style,
                                       &layout) != NKCANVAS_ERROR_INVALID_ARGUMENT)
        return 14;
    invalid_paragraph_style = paragraph_style;
    invalid_paragraph_style.direction = (nkcanvas_text_direction)-1;
    if (nkcanvas_text_layout_create_styled(fonts, "NativeKit مرحبا", 300.0f, &text_style,
                                       &invalid_paragraph_style,
                                       &layout) != NKCANVAS_ERROR_INVALID_ARGUMENT)
        return 15;
    nkcanvas_text_style serif_style = text_style;
    serif_style.family = NKCANVAS_FONT_FAMILY_SERIF;
    nkcanvas_paragraph_style indented_style = paragraph_style;
    indented_style.alignment = NKCANVAS_TEXT_ALIGN_START;
    indented_style.first_line_indent = 24.0f;
    nkcanvas_resource serif_layout = {0};
    nkcanvas_text_caret serif_caret = {0};
    if (nkcanvas_text_layout_create_styled(fonts, "Serif indented", 300.0f, &serif_style,
                                           &indented_style, &serif_layout) != NKCANVAS_OK ||
        nkcanvas_text_layout_caret(serif_layout, (nkcanvas_text_position){0, 0}, &serif_caret) != NKCANVAS_OK ||
        serif_caret.x < 23.9f || serif_caret.x > 24.1f ||
        nkcanvas_resource_destroy(serif_layout) != NKCANVAS_OK)
        return 15;
    if (nkcanvas_text_layout_create_styled(fonts, "NativeKit مرحبا", 300.0f, &text_style,
                                       &paragraph_style, &layout) != NKCANVAS_OK)
        return 7;
    const nkcanvas_color red = {1, 0, 0, 1}, green = {0, 1, 0, 1}, none = {0, 0, 0, 0};
    const nkcanvas_text_paint_run paint_runs[] = {
        {0, 3, NKCANVAS_TEXT_PAINT_COLOR | NKCANVAS_TEXT_PAINT_UNDERLINE, red, none, none},
        {5, 8, NKCANVAS_TEXT_PAINT_MARK, none, none, green}};
    const nkcanvas_text_paint_run invalid_runs[] = {{0, 3, NKCANVAS_TEXT_PAINT_COLOR, red, none, none},
                                                    {2, 5, NKCANVAS_TEXT_PAINT_COLOR, green, none, none}};
    const nkcanvas_text_paint_run outside_run = {0, 1000, NKCANVAS_TEXT_PAINT_COLOR, red, none, none};
    const nkcanvas_text_paint_run invalid_color = {0, 1, NKCANVAS_TEXT_PAINT_COLOR, {2, 0, 0, 1}, none, none};
    const nkcanvas_text_paint_run unknown_flag = {0, 1, 32, red, none, none};
    if (nkcanvas_text_layout_set_paint_runs(layout, paint_runs, 2) != NKCANVAS_OK ||
        nkcanvas_text_layout_set_color(layout, (nkcanvas_color){0, 0, 1, 1}) != NKCANVAS_OK ||
        nkcanvas_text_layout_set_paint_runs(layout, invalid_runs, 2) != NKCANVAS_ERROR_INVALID_ARGUMENT ||
        nkcanvas_text_layout_set_paint_runs(layout, &outside_run, 1) != NKCANVAS_ERROR_INVALID_ARGUMENT ||
        nkcanvas_text_layout_set_paint_runs(layout, &invalid_color, 1) != NKCANVAS_ERROR_INVALID_ARGUMENT ||
        nkcanvas_text_layout_set_paint_runs(layout, &unknown_flag, 1) != NKCANVAS_ERROR_INVALID_ARGUMENT ||
        nkcanvas_text_layout_set_paint_runs(layout, NULL, 1) != NKCANVAS_ERROR_INVALID_ARGUMENT ||
        nkcanvas_text_layout_set_paint_runs((nkcanvas_resource){0}, NULL, 0) != NKCANVAS_ERROR_INVALID_HANDLE ||
        nkcanvas_text_layout_set_paint_runs(layout, NULL, 0) != NKCANVAS_OK)
        return 22;
    nkcanvas_resource later_layout = {0};
    if (nkcanvas_font_collection_add(fonts, NKCANVAS_TEST_FONT_PATH, NKCANVAS_FONT_FAMILY_DEFAULT) != NKCANVAS_OK ||
        nkcanvas_text_layout_create(fonts, "copy-on-write", 200.0f, 16.0f, &later_layout) != NKCANVAS_OK ||
        nkcanvas_resource_destroy(later_layout) != NKCANVAS_OK)
        return 16;
    nkcanvas_text_metrics metrics = {0};
    nkcanvas_text_position position = {0};
    nkcanvas_text_caret caret = {0};
    if (nkcanvas_text_layout_measure(layout, &metrics) != NKCANVAS_OK || metrics.width <= 0.0f ||
        nkcanvas_text_layout_hit_test(layout, 0.0f, 0.0f, &position) != NKCANVAS_OK ||
        nkcanvas_text_layout_caret(layout, position, &caret) != NKCANVAS_OK)
        return 8;
    uint32_t selection_bytes = 0;
    const nkcanvas_text_position selection_start = {0, 0};
    const nkcanvas_text_position selection_end = {9, 0};
    if (nkcanvas_text_layout_get_selection_rects(layout, selection_start, selection_end, NULL,
                                             &selection_bytes) != NKCANVAS_OK ||
        selection_bytes < sizeof(nkcanvas_text_rect) || selection_bytes % sizeof(nkcanvas_text_rect) != 0)
        return 17;
    nkcanvas_text_rect selection_rects[16] = {0};
    uint32_t selection_capacity = (uint32_t)sizeof(selection_rects);
    if (selection_bytes > selection_capacity ||
        nkcanvas_text_layout_get_selection_rects(layout, selection_start, selection_end,
                                             (uint8_t *)selection_rects,
                                             &selection_capacity) != NKCANVAS_OK ||
        selection_capacity != selection_bytes ||
        selection_rects[0].struct_size != sizeof(nkcanvas_text_rect) ||
        selection_rects[0].width <= 0.0f || selection_rects[0].height <= 0.0f)
        return 18;
    uint32_t collapsed_bytes = 0;
    if (nkcanvas_text_layout_get_selection_rects(layout, selection_start, selection_start, NULL,
                                             &collapsed_bytes) != NKCANVAS_OK ||
        collapsed_bytes != 0 ||
        nkcanvas_text_layout_get_selection_rects(layout, (nkcanvas_text_position){0, 5}, selection_end,
                                             NULL, &collapsed_bytes) != NKCANVAS_ERROR_INVALID_ARGUMENT)
        return 19;
    nkcanvas_resource grapheme_layout = {0};
    int32_t grapheme_next = -1;
    int32_t grapheme_previous = -1;
    const char grapheme_text[] = "a\xcc\x81"
                                 "b";
    if (nkcanvas_text_layout_create(fonts, grapheme_text, 120.0f, 18.0f, &grapheme_layout) != NKCANVAS_OK ||
        nkcanvas_text_layout_next_grapheme(grapheme_layout, 0, &grapheme_next) != NKCANVAS_OK ||
        nkcanvas_text_layout_previous_grapheme(grapheme_layout, 2, &grapheme_previous) != NKCANVAS_OK ||
        grapheme_next != 2 || grapheme_previous != 0 ||
        nkcanvas_text_layout_next_grapheme(grapheme_layout, -1, &grapheme_next) !=
            NKCANVAS_ERROR_INVALID_ARGUMENT ||
        nkcanvas_resource_destroy(grapheme_layout) != NKCANVAS_OK)
        return 20;
    nkcanvas_resource word_layout = {0};
    const char word_text[] = "one two caf\xc3\xa9\nnext";
    int32_t word_start = -1;
    int32_t word_end = -1;
    int32_t word_offset = -1;
    /* Identical layouts share their collection's engine; changing one leaves the other alone. */
    {
        nkcanvas_resource a = {0}, b = {0};
        nkcanvas_text_metrics before = {0}, after = {0};
        const uint8_t grid[12] = {0, 0, 0, 0, 0, 0, 0xc8, 0x42, 0, 0, 0x48, 0x43};
        int32_t next = 0;
        if (nkcanvas_text_layout_create(fonts, "ab", 400.0f, 18.0f, &a) != NKCANVAS_OK ||
            nkcanvas_text_layout_create(fonts, "ab", 400.0f, 18.0f, &b) != NKCANVAS_OK ||
            nkcanvas_text_layout_measure(b, &before) != NKCANVAS_OK ||
            nkcanvas_text_layout_set_grid_positions(a, grid, sizeof(grid)) != NKCANVAS_OK ||
            nkcanvas_text_layout_measure(b, &after) != NKCANVAS_OK || after.width != before.width ||
            nkcanvas_text_layout_edit(a, 2, 2, " longer") != NKCANVAS_OK ||
            nkcanvas_text_layout_measure(b, &after) != NKCANVAS_OK || after.width != before.width ||
            nkcanvas_text_layout_next_grapheme(b, 2, &next) != NKCANVAS_OK || next != 2 ||
            nkcanvas_text_layout_next_grapheme(a, 2, &next) != NKCANVAS_OK || next != 3 ||
            nkcanvas_resource_destroy(a) != NKCANVAS_OK ||
            nkcanvas_text_layout_measure(b, &after) != NKCANVAS_OK || after.width != before.width ||
            nkcanvas_resource_destroy(b) != NKCANVAS_OK)
            return 50;
    }
    if (nkcanvas_text_layout_create(fonts, word_text, 400.0f, 18.0f, &word_layout) != NKCANVAS_OK)
        return 22;
    if (nkcanvas_text_layout_word_range_at(word_layout, 5, &word_start, &word_end) != NKCANVAS_OK ||
        word_start != 4 || word_end != 7)
        return 23;
    if (nkcanvas_text_layout_move_word(word_layout, 0, 1, NKCANVAS_TEXT_NAVIGATION_BEHAVIOR_STANDARD,
                                   &word_offset) != NKCANVAS_OK ||
        word_offset != 4)
        return 24;
    if (nkcanvas_text_layout_move_word(word_layout, 4, 1, NKCANVAS_TEXT_NAVIGATION_BEHAVIOR_MACOS,
                                   &word_offset) != NKCANVAS_OK ||
        word_offset != 7)
        return 25;
    if (nkcanvas_text_layout_move_word(word_layout, 8, -1, NKCANVAS_TEXT_NAVIGATION_BEHAVIOR_STANDARD,
                                   &word_offset) != NKCANVAS_OK ||
        word_offset != 4)
        return 26;
    if (nkcanvas_text_layout_move_paragraph(word_layout, 5, 1, NKCANVAS_TEXT_NAVIGATION_BEHAVIOR_STANDARD,
                                        &word_offset) != NKCANVAS_OK ||
        word_offset != 13)
        return 27;
    if (nkcanvas_text_layout_move_paragraph(word_layout, 13, -1, NKCANVAS_TEXT_NAVIGATION_BEHAVIOR_STANDARD,
                                        &word_offset) != NKCANVAS_OK ||
        word_offset != 0)
        return 28;
    if (nkcanvas_text_layout_move_paragraph(word_layout, 5, 1, NKCANVAS_TEXT_NAVIGATION_BEHAVIOR_MACOS,
                                        &word_offset) != NKCANVAS_OK ||
        word_offset != 12)
        return 29;
    if (nkcanvas_text_layout_line_range_at(word_layout, 5, &word_start, &word_end) != NKCANVAS_OK ||
        word_start > 5 || word_end <= 5)
        return 30;
    if (nkcanvas_text_layout_word_range_at(word_layout, -1, &word_start, &word_end) !=
            NKCANVAS_ERROR_INVALID_ARGUMENT ||
        nkcanvas_text_layout_move_word(word_layout, 0, 0, NKCANVAS_TEXT_NAVIGATION_BEHAVIOR_STANDARD,
                                   &word_offset) != NKCANVAS_ERROR_INVALID_ARGUMENT)
        return 31;
    if (nkcanvas_resource_destroy(word_layout) != NKCANVAS_OK)
        return 32;
    text_style.letter_spacing = 0.0f;
    paragraph_style.alignment = NKCANVAS_TEXT_ALIGN_START;
    if (nkcanvas_text_layout_update(layout, "NativeKit updated مرحبا", 280.0f, &text_style,
                                &paragraph_style) != NKCANVAS_OK)
        return 8;
    uint32_t line_rect_bytes = 0;
    if (nkcanvas_text_layout_get_line_rects(layout, 0, 4, 0.0f, 100.0f,
                                        NULL, &line_rect_bytes) != NKCANVAS_OK ||
        line_rect_bytes == 0 ||
        nkcanvas_text_layout_get_line_rects(layout, 4, 1, 0.0f, 100.0f,
                                        NULL, &line_rect_bytes) != NKCANVAS_ERROR_INVALID_ARGUMENT)
        return 33;
    if (nkcanvas_resource_destroy(layout) != NKCANVAS_OK ||
        nkcanvas_text_layout_measure(layout, &metrics) != NKCANVAS_ERROR_INVALID_HANDLE ||
        nkcanvas_resource_destroy(fonts) != NKCANVAS_OK)
        return 9;
    if (nkcanvas_resource_destroy(image) != NKCANVAS_OK || nkcanvas_resource_destroy(gradient) != NKCANVAS_OK ||
        nkcanvas_resource_destroy(paint) != NKCANVAS_OK || nkcanvas_resource_destroy(path) != NKCANVAS_OK ||
        nkcanvas_resource_destroy(path) != NKCANVAS_ERROR_INVALID_HANDLE)
        return 10;
    return 0;
}
