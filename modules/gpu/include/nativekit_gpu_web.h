#ifndef NATIVEKIT_GPU_WEB_H
#define NATIVEKIT_GPU_WEB_H

#include "nativekit_gpu.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(__EMSCRIPTEN__)
/**
 * Web only: replaces the pixels of an RGBA8 image with `Module.nkImageSources[source]`, an
 * ImageBitmap (or other TexImageSource) of the image's size, without a CPU copy. Does nothing when
 * the page holds no such source. The image keeps its texture.
 */
NKGPU_API nkgpu_result nkgpu_image_update_web_source(nkgpu_renderer renderer, nkgpu_image image,
                                                     uint32_t source);
#endif

#ifdef __cplusplus
}
#endif

#endif
