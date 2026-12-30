#include "headless_context.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <new>
#include <unordered_map>

namespace {

using EGLBoolean = unsigned int;
using EGLint = int32_t;
using EGLenum = unsigned int;
using EGLDisplay = void *;
using EGLConfig = void *;
using EGLSurface = void *;
using EGLContext = void *;
using EGLDeviceEXT = void *;
using EGLNativeDisplayType = void *;

constexpr EGLBoolean kEglFalse = 0;
constexpr EGLDisplay kEglNoDisplay = nullptr;
constexpr EGLSurface kEglNoSurface = nullptr;
constexpr EGLContext kEglNoContext = nullptr;

constexpr EGLint kEglNone = 0x3038;
constexpr EGLint kEglExtensions = 0x3055;
constexpr EGLint kEglSurfaceType = 0x3033;
constexpr EGLint kEglPbufferBit = 0x0001;
constexpr EGLint kEglRenderableType = 0x3040;
constexpr EGLint kEglOpenglBit = 0x0008;
constexpr EGLint kEglOpenglEs3Bit = 0x0040;
constexpr EGLint kEglColorBufferType = 0x303F;
constexpr EGLint kEglRgbBuffer = 0x308E;
constexpr EGLint kEglRedSize = 0x3024;
constexpr EGLint kEglGreenSize = 0x3023;
constexpr EGLint kEglBlueSize = 0x3022;
constexpr EGLint kEglAlphaSize = 0x3021;
constexpr EGLint kEglWidth = 0x3057;
constexpr EGLint kEglHeight = 0x3056;
constexpr EGLint kEglContextMajorVersion = 0x3098;
constexpr EGLint kEglContextMinorVersion = 0x30FB;
constexpr EGLint kEglContextOpenGlProfileMask = 0x30FD;
constexpr EGLint kEglContextOpenGlCoreProfileBit = 0x00000001;

constexpr EGLenum kEglOpenglApi = 0x30A2;
constexpr EGLenum kEglOpenglEsApi = 0x30A0;
constexpr EGLenum kEglPlatformDeviceExt = 0x313F;
constexpr EGLenum kEglPlatformSurfacelessMesa = 0x31DD;

using EglGetErrorFn = EGLint (*)();
using EglGetDisplayFn = EGLDisplay (*)(EGLNativeDisplayType);
using EglGetPlatformDisplayFn = EGLDisplay (*)(EGLenum, void *, const intptr_t *);
using EglGetPlatformDisplayExtFn = EGLDisplay (*)(EGLenum, void *, const EGLint *);
using EglQueryDevicesExtFn = EGLBoolean (*)(EGLint, EGLDeviceEXT *, EGLint *);
using EglInitializeFn = EGLBoolean (*)(EGLDisplay, EGLint *, EGLint *);
using EglTerminateFn = EGLBoolean (*)(EGLDisplay);
using EglBindApiFn = EGLBoolean (*)(EGLenum);
using EglChooseConfigFn = EGLBoolean (*)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
using EglCreateContextFn = EGLContext (*)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
using EglDestroyContextFn = EGLBoolean (*)(EGLDisplay, EGLContext);
using EglCreatePbufferSurfaceFn = EGLSurface (*)(EGLDisplay, EGLConfig, const EGLint *);
using EglDestroySurfaceFn = EGLBoolean (*)(EGLDisplay, EGLSurface);
using EglMakeCurrentFn = EGLBoolean (*)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
using EglGetCurrentContextFn = EGLContext (*)();
using EglQueryStringFn = const char *(*)(EGLDisplay, EGLint);
using EglGetProcAddressFn = void *(*)(const char *);

struct EglFns {
    EglGetErrorFn get_error = nullptr;
    EglGetDisplayFn get_display = nullptr;
    EglGetPlatformDisplayFn get_platform_display = nullptr;
    EglGetPlatformDisplayExtFn get_platform_display_ext = nullptr;
    EglQueryDevicesExtFn query_devices_ext = nullptr;
    EglInitializeFn initialize = nullptr;
    EglTerminateFn terminate = nullptr;
    EglBindApiFn bind_api = nullptr;
    EglChooseConfigFn choose_config = nullptr;
    EglCreateContextFn create_context = nullptr;
    EglDestroyContextFn destroy_context = nullptr;
    EglCreatePbufferSurfaceFn create_pbuffer_surface = nullptr;
    EglDestroySurfaceFn destroy_surface = nullptr;
    EglMakeCurrentFn make_current = nullptr;
    EglGetCurrentContextFn get_current_context = nullptr;
    EglQueryStringFn query_string = nullptr;
    EglGetProcAddressFn get_proc_address = nullptr;
};

void set_err(char *buf, size_t size, const char *msg) {
    if (!buf || size == 0)
        return;
    std::snprintf(buf, size, "%s", msg ? msg : "headless EGL error");
}

bool has_extension(const char *exts, const char *needle) {
    if (!exts || !needle)
        return false;
    const size_t nlen = std::strlen(needle);
    const char *p = exts;
    while ((p = std::strstr(p, needle)) != nullptr) {
        const bool start_ok = (p == exts) || (p[-1] == ' ');
        const bool end_ok = (p[nlen] == '\0') || (p[nlen] == ' ');
        if (start_ok && end_ok)
            return true;
        p += nlen;
    }
    return false;
}

template <typename Fn> bool load_sym(void *lib, const char *name, Fn *out) {
    void *sym = dlsym(lib, name);
    if (!sym)
        return false;
    std::memcpy(out, &sym, sizeof(sym));
    return true;
}

template <typename Fn>
void load_ext_sym(void *lib, EglGetProcAddressFn get_proc, const char *name, Fn *out) {
    void *sym = get_proc ? get_proc(name) : nullptr;
    if (!sym)
        sym = dlsym(lib, name);
    if (sym)
        std::memcpy(out, &sym, sizeof(sym));
}

EGLDisplay open_headless_display(const EglFns &egl) {
    // 1. Prefer EGL_PLATFORM_SURFACELESS_MESA (works with GPU render nodes and llvmpipe, zero
    // X11/Wayland).
    if (egl.get_platform_display) {
        EGLDisplay d =
            egl.get_platform_display(kEglPlatformSurfacelessMesa, kEglNoDisplay, nullptr);
        if (d != kEglNoDisplay) {
            EGLint maj = 0, min = 0;
            if (egl.initialize(d, &maj, &min) != kEglFalse)
                return d;
        }
    }
    if (egl.get_platform_display_ext) {
        EGLDisplay d =
            egl.get_platform_display_ext(kEglPlatformSurfacelessMesa, kEglNoDisplay, nullptr);
        if (d != kEglNoDisplay) {
            EGLint maj = 0, min = 0;
            if (egl.initialize(d, &maj, &min) != kEglFalse)
                return d;
        }
    }
    // 2. Enumerate EGL devices (supports proprietary NVIDIA and headless DRM/GBM devices).
    if (egl.query_devices_ext && (egl.get_platform_display_ext || egl.get_platform_display)) {
        EGLDeviceEXT devices[16]{};
        EGLint count = 0;
        if (egl.query_devices_ext(16, devices, &count) != kEglFalse && count > 0) {
            for (EGLint i = 0; i < count; ++i) {
                EGLDisplay d =
                    egl.get_platform_display_ext
                        ? egl.get_platform_display_ext(kEglPlatformDeviceExt, devices[i], nullptr)
                        : egl.get_platform_display(kEglPlatformDeviceExt, devices[i], nullptr);
                if (d != kEglNoDisplay) {
                    EGLint maj = 0, min = 0;
                    if (egl.initialize(d, &maj, &min) != kEglFalse)
                        return d;
                }
            }
        }
    }
    // 3. Fallback to default display.
    EGLDisplay d = egl.get_display(kEglNoDisplay);
    if (d != kEglNoDisplay) {
        EGLint maj = 0, min = 0;
        if (egl.initialize(d, &maj, &min) != kEglFalse)
            return d;
    }
    return kEglNoDisplay;
}

std::mutex g_egl_display_mutex;
std::unordered_map<EGLDisplay, size_t> g_egl_display_refs;

EGLDisplay retain_headless_display(const EglFns &egl) {
    std::lock_guard<std::mutex> lock(g_egl_display_mutex);
    EGLDisplay display = open_headless_display(egl);
    if (display != kEglNoDisplay)
        ++g_egl_display_refs[display];
    return display;
}

void release_headless_display(const EglFns &egl, EGLDisplay display) {
    if (display == kEglNoDisplay)
        return;
    std::lock_guard<std::mutex> lock(g_egl_display_mutex);
    auto it = g_egl_display_refs.find(display);
    if (it != g_egl_display_refs.end()) {
        if (--it->second > 0)
            return;
        g_egl_display_refs.erase(it);
    }
    egl.terminate(display);
}

} // namespace

struct nk_gpu_headless_context {
    void *lib = nullptr;
    EglFns egl{};
    EGLDisplay display = kEglNoDisplay;
    EGLSurface surface = kEglNoSurface;
    EGLContext context = kEglNoContext;
};

bool nk_gpu_headless_create(nk_graphics_api api, nk_gpu_headless_context **out_ctx,
                            uint64_t *out_native_device, uint64_t *out_native_context,
                            char *err_buf, size_t err_size) {
    if (!out_ctx) {
        set_err(err_buf, err_size, "out_ctx is null");
        return false;
    }
    *out_ctx = nullptr;
    if (api != NK_GRAPHICS_OPENGL && api != NK_GRAPHICS_OPENGL_ES) {
        set_err(err_buf, err_size, "unsupported graphics API for Linux headless EGL");
        return false;
    }

    void *lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!lib)
        lib = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        set_err(err_buf, err_size, "could not load libEGL.so.1");
        return false;
    }

    EglFns egl{};
    const bool loaded = load_sym(lib, "eglGetError", &egl.get_error) &&
                        load_sym(lib, "eglGetDisplay", &egl.get_display) &&
                        load_sym(lib, "eglInitialize", &egl.initialize) &&
                        load_sym(lib, "eglTerminate", &egl.terminate) &&
                        load_sym(lib, "eglBindAPI", &egl.bind_api) &&
                        load_sym(lib, "eglChooseConfig", &egl.choose_config) &&
                        load_sym(lib, "eglCreateContext", &egl.create_context) &&
                        load_sym(lib, "eglDestroyContext", &egl.destroy_context) &&
                        load_sym(lib, "eglCreatePbufferSurface", &egl.create_pbuffer_surface) &&
                        load_sym(lib, "eglDestroySurface", &egl.destroy_surface) &&
                        load_sym(lib, "eglMakeCurrent", &egl.make_current) &&
                        load_sym(lib, "eglGetCurrentContext", &egl.get_current_context) &&
                        load_sym(lib, "eglQueryString", &egl.query_string) &&
                        load_sym(lib, "eglGetProcAddress", &egl.get_proc_address);
    if (!loaded) {
        dlclose(lib);
        set_err(err_buf, err_size, "libEGL is missing required core entry points");
        return false;
    }
    load_ext_sym(lib, egl.get_proc_address, "eglGetPlatformDisplay", &egl.get_platform_display);
    load_ext_sym(lib, egl.get_proc_address, "eglGetPlatformDisplayEXT",
                 &egl.get_platform_display_ext);
    load_ext_sym(lib, egl.get_proc_address, "eglQueryDevicesEXT", &egl.query_devices_ext);

    EGLDisplay display = retain_headless_display(egl);
    if (display == kEglNoDisplay) {
        dlclose(lib);
        set_err(err_buf, err_size, "failed to initialize headless EGL display");
        return false;
    }

    const bool is_gles = (api == NK_GRAPHICS_OPENGL_ES);
    if (egl.bind_api(is_gles ? kEglOpenglEsApi : kEglOpenglApi) == kEglFalse) {
        release_headless_display(egl, display);
        dlclose(lib);
        set_err(err_buf, err_size,
                is_gles ? "eglBindAPI(OPENGL_ES) failed" : "eglBindAPI(OPENGL) failed");
        return false;
    }

    const char *exts = egl.query_string(display, kEglExtensions);
    const bool surfaceless = has_extension(exts, "EGL_KHR_surfaceless_context");
    const EGLint renderable = is_gles ? kEglOpenglEs3Bit : kEglOpenglBit;

    EGLConfig config = nullptr;
    EGLint num_configs = 0;
    const EGLint config_attrs[] = {kEglSurfaceType,
                                   surfaceless ? 0 : kEglPbufferBit,
                                   kEglRenderableType,
                                   renderable,
                                   kEglColorBufferType,
                                   kEglRgbBuffer,
                                   kEglRedSize,
                                   8,
                                   kEglGreenSize,
                                   8,
                                   kEglBlueSize,
                                   8,
                                   kEglAlphaSize,
                                   8,
                                   kEglNone};
    if (egl.choose_config(display, config_attrs, &config, 1, &num_configs) == kEglFalse ||
        num_configs < 1) {
        // Retry with pbuffer bit if surfaceless config match returned 0.
        const EGLint pbuf_attrs[] = {kEglSurfaceType,
                                     kEglPbufferBit,
                                     kEglRenderableType,
                                     renderable,
                                     kEglColorBufferType,
                                     kEglRgbBuffer,
                                     kEglRedSize,
                                     8,
                                     kEglGreenSize,
                                     8,
                                     kEglBlueSize,
                                     8,
                                     kEglAlphaSize,
                                     8,
                                     kEglNone};
        if (egl.choose_config(display, pbuf_attrs, &config, 1, &num_configs) == kEglFalse ||
            num_configs < 1) {
            release_headless_display(egl, display);
            dlclose(lib);
            set_err(err_buf, err_size, "eglChooseConfig found no matching OpenGL 3.3/ES3 config");
            return false;
        }
    }

    EGLContext context = kEglNoContext;
    if (is_gles) {
        const EGLint ctx_attrs[] = {kEglContextMajorVersion, 3, kEglContextMinorVersion, 0,
                                    kEglNone};
        context = egl.create_context(display, config, kEglNoContext, ctx_attrs);
    } else {
        const EGLint ctx_attrs[] = {kEglContextMajorVersion,
                                    3,
                                    kEglContextMinorVersion,
                                    3,
                                    kEglContextOpenGlProfileMask,
                                    kEglContextOpenGlCoreProfileBit,
                                    kEglNone};
        context = egl.create_context(display, config, kEglNoContext, ctx_attrs);
    }
    if (context == kEglNoContext) {
        release_headless_display(egl, display);
        dlclose(lib);
        set_err(err_buf, err_size, "eglCreateContext failed for headless context");
        return false;
    }

    EGLSurface surface = kEglNoSurface;
    bool made_current = false;
    if (surfaceless) {
        made_current =
            (egl.make_current(display, kEglNoSurface, kEglNoSurface, context) != kEglFalse);
    }
    if (!made_current) {
        const EGLint pbuf_surface_attrs[] = {kEglWidth, 1, kEglHeight, 1, kEglNone};
        surface = egl.create_pbuffer_surface(display, config, pbuf_surface_attrs);
        if (surface != kEglNoSurface) {
            made_current = (egl.make_current(display, surface, surface, context) != kEglFalse);
        }
    }
    if (!made_current) {
        if (surface != kEglNoSurface)
            egl.destroy_surface(display, surface);
        egl.destroy_context(display, context);
        release_headless_display(egl, display);
        dlclose(lib);
        set_err(err_buf, err_size, "eglMakeCurrent failed for headless context");
        return false;
    }

    auto *ctx = new (std::nothrow) nk_gpu_headless_context();
    if (!ctx) {
        egl.make_current(display, kEglNoSurface, kEglNoSurface, kEglNoContext);
        if (surface != kEglNoSurface)
            egl.destroy_surface(display, surface);
        egl.destroy_context(display, context);
        release_headless_display(egl, display);
        dlclose(lib);
        set_err(err_buf, err_size, "out of memory allocating headless EGL context");
        return false;
    }
    ctx->lib = lib;
    ctx->egl = egl;
    ctx->display = display;
    ctx->surface = surface;
    ctx->context = context;
    *out_ctx = ctx;
    if (out_native_device)
        *out_native_device = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(display));
    if (out_native_context)
        *out_native_context = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(context));
    return true;
}

bool nk_gpu_headless_make_current(nk_gpu_headless_context *ctx, char *err_buf, size_t err_size) {
    if (!ctx) {
        set_err(err_buf, err_size, "headless EGL context is null");
        return false;
    }
    if (ctx->egl.get_current_context() == ctx->context)
        return true;
    if (ctx->egl.make_current(ctx->display, ctx->surface, ctx->surface, ctx->context) ==
        kEglFalse) {
        set_err(err_buf, err_size, "eglMakeCurrent failed for headless context");
        return false;
    }
    return true;
}

void nk_gpu_headless_destroy(nk_gpu_headless_context *ctx) {
    if (!ctx)
        return;
    if (ctx->egl.get_current_context && ctx->egl.get_current_context() == ctx->context) {
        ctx->egl.make_current(ctx->display, kEglNoSurface, kEglNoSurface, kEglNoContext);
    }
    if (ctx->context != kEglNoContext)
        ctx->egl.destroy_context(ctx->display, ctx->context);
    if (ctx->surface != kEglNoSurface)
        ctx->egl.destroy_surface(ctx->display, ctx->surface);
    if (ctx->display != kEglNoDisplay)
        release_headless_display(ctx->egl, ctx->display);
    if (ctx->lib)
        dlclose(ctx->lib);
    delete ctx;
}
