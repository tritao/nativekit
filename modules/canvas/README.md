# NativeKit Canvas (`NativeKit::canvas`)

Optional retained 2D rendering, vector path, rich text shaping/editing, and layer compositing module built on top of `NativeKit::gpu`.

## Capabilities

- **Retained display lists** (`nkcanvas_display_list_*`): validated binary command streams for transforms, clips, filled/stroked paths, linear gradients, box shadows, crisp borders, images, text layouts, and isolated layers.
- **Vector paths**: NanoVG-backed path tessellation and geometry caching (`nkcanvas_path_*`, `nkcanvas_paint_*`).
- **Rich text engine**: Skribidi + HarfBuzz + SheenBidi + libunibreak shaping, bidirectional text, line wrapping, glyph atlas rasterization, hit-testing, caret/selection geometry, grapheme/word/line/paragraph navigation, color ranges, and system font discovery (`nkcanvas_font_collection_*`, `nkcanvas_text_layout_*`).
- **Layer compositor**: Isolated offscreen layers, alpha masks, Gaussian blur, drop shadows, color matrices, backdrop effects, and custom fragment shaders (`nkcanvas_renderer_*`).

## Building

Enable `NK_BUILD_GPU=ON` and `NK_BUILD_CANVAS=ON`:

```cmake
find_package(NativeKit 0.1 REQUIRED COMPONENTS gpu canvas)
target_link_libraries(app PRIVATE NativeKit::nativekit NativeKit::gpu NativeKit::canvas)
```

See [`examples/canvas_c_api/showcase.cpp`](examples/canvas_c_api/showcase.cpp) for a standalone C/C++ example.
