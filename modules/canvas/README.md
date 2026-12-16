# NativeKit canvas module

The optional canvas module provides NativeKit's C ABI for retained 2D vector
drawing, rich text layout, image decoding/sampling, and layered GPU compositing
on top of `NativeKit::gpu`. Enable it with `-DNK_BUILD_GPU=ON -DNK_BUILD_CANVAS=ON`
after initializing its submodules under `modules/canvas/vendor/`.

## Public headers

- `nativekit_canvas.h`: C ABI for `nkcanvas_renderer`, `nkcanvas_display_list`,
  retained resources (`path`, `paint`, `image`, `effect_chain`, `mask`,
  `font_collection`, `text_layout`, `render_target`), and frame submission
  (`nkcanvas_renderer_render_frame`, `nkcanvas_frame_step_display_list`).
- `nativekit_canvas_builder.h`: optional pure-C99 header-only display-list
  builder (`nkcanvas_builder`) that wraps `nkcanvas_display_list_submit()` with
  typed command emitters and growable backing storage.

## Build options

| Option | Default | Purpose |
|---|---|---|
| `NK_BUILD_CANVAS` | `OFF` | Build `NativeKit::canvas` (requires `NK_BUILD_GPU=ON`) |
| `NKCANVAS_ENABLE_BUDOUX` | `OFF` | Include Skribidi's BudouX CJK word-break models |
| `NKCANVAS_ENABLE_SECTION_GC` | `ON` | Compile with `-ffunction-sections -fdata-sections` and `--gc-sections` |
| `NKCANVAS_ENABLE_WEB_SIZE_OPTIMIZATION` | `ON` | Compile Emscripten Release builds with `-Os` |
| `NKCANVAS_ENABLE_RELEASE_RENDER_VERIFICATION` | `OFF` | Keep render verification hooks in Release builds |

## Vendored dependencies (`modules/canvas/vendor/`)

- `nanovg`: vector path tessellation core (`nanovg.c`)
- `skribidi`: paragraph layout, shaping, bidi, and glyph rasterization
- `harfbuzz`: OpenType text shaping
- `sheenbidi`: Unicode bidirectional algorithm
- `libunibreak`: Unicode line/word/grapheme breaking
- `budouxc`: optional CJK word-break models (when `NKCANVAS_ENABLE_BUDOUX=ON`)

## Tests and examples

```sh
cmake -S . -B build -GNinja -DNK_BUILD_GPU=ON -DNK_BUILD_CANVAS=ON -DNK_BUILD_TESTS=ON -DNK_BUILD_EXAMPLES=ON
cmake --build build
ctest --test-dir build --output-on-failure -R '^nativekit_canvas_'
```
