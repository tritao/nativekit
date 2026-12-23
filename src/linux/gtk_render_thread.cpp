#include "linux/gtk_render_thread.hpp"

#include "core/error.hpp"
#include "core/executor.hpp"
#include "linux/gtk_pacing_trace.hpp"

#include <condition_variable>
#include <dlfcn.h>
#include <type_traits>

namespace nk::gtk {
namespace {

/* GLX and EGL are loaded at run time, as the GTK backend loads GL; these are the few types and
 * values used. */
using GlxDisplay = void;
using GlxContext = void *;
using GlxFbConfig = void *;
using EglDisplay = void *;
using EglContext = void *;
using EglConfig = void *;

constexpr int glx_screen = 0x800C;
constexpr int glx_fbconfig_id = 0x8013;
constexpr int glx_context_major_version = 0x2091;
constexpr int glx_context_minor_version = 0x2092;
constexpr int glx_context_flags = 0x2094;
constexpr int glx_context_profile_mask = 0x9126;
constexpr int glx_context_core_profile_bit = 0x0001;
constexpr int glx_context_compatibility_profile_bit = 0x0002;
constexpr int glx_context_es_profile_bit = 0x0004;

constexpr int egl_none = 0x3038;
constexpr int egl_config_id = 0x3028;
constexpr int egl_context_client_type = 0x3097;
constexpr int egl_context_major_version = 0x3098;
constexpr int egl_context_minor_version = 0x30FB;
constexpr int egl_context_opengl_profile_mask = 0x30FD;
constexpr int egl_context_opengl_forward_compatible = 0x31B1;
constexpr int egl_true = 1;
constexpr unsigned egl_opengl_api = 0x30A2;

constexpr unsigned gl_texture_2d = 0x0DE1;
constexpr unsigned gl_texture_binding_2d = 0x8069;
constexpr unsigned gl_texture_min_filter = 0x2801;
constexpr unsigned gl_texture_mag_filter = 0x2800;
constexpr unsigned gl_nearest = 0x2600;
constexpr unsigned gl_rgba8 = 0x8058;
constexpr unsigned gl_rgba = 0x1908;
constexpr unsigned gl_unsigned_byte = 0x1401;
constexpr unsigned gl_renderbuffer = 0x8D41;
constexpr unsigned gl_renderbuffer_binding = 0x8CA7;
constexpr unsigned gl_depth24_stencil8 = 0x88F0;
constexpr unsigned gl_framebuffer = 0x8D40;
constexpr unsigned gl_read_framebuffer = 0x8CA8;
constexpr unsigned gl_draw_framebuffer = 0x8CA9;
constexpr unsigned gl_draw_framebuffer_binding = 0x8CA6;
constexpr unsigned gl_read_framebuffer_binding = 0x8CAA;
constexpr unsigned gl_color_attachment0 = 0x8CE0;
constexpr unsigned gl_depth_stencil_attachment = 0x821A;
constexpr unsigned gl_framebuffer_complete = 0x8CD5;
constexpr unsigned gl_color_buffer_bit = 0x4000;
constexpr unsigned gl_scissor_test = 0x0C11;
constexpr unsigned gl_sync_gpu_commands_complete = 0x9117;
constexpr uint64_t gl_timeout_ignored = ~uint64_t{0};
constexpr unsigned gl_major_version = 0x821B;
constexpr unsigned gl_minor_version = 0x821C;
constexpr unsigned gl_context_flags = 0x821E;
constexpr unsigned gl_context_profile_mask = 0x9126;
constexpr unsigned gl_timestamp = 0x8E28;
constexpr unsigned gl_query_result = 0x8866;
constexpr unsigned gl_query_result_available = 0x8867;

void *library(const char *name) {
    return dlopen(name, RTLD_LAZY | RTLD_LOCAL);
}

void *symbol(void *from, const char *name) {
    return from ? dlsym(from, name) : nullptr;
}

} // namespace

struct GlFunctions {
    void (*get_integerv)(unsigned, int *) = nullptr;
    void (*gen_textures)(int, unsigned *) = nullptr;
    void (*delete_textures)(int, const unsigned *) = nullptr;
    void (*bind_texture)(unsigned, unsigned) = nullptr;
    void (*tex_parameteri)(unsigned, unsigned, int) = nullptr;
    void (*tex_image_2d)(unsigned, int, int, int, int, int, unsigned, unsigned,
                         const void *) = nullptr;
    void (*gen_renderbuffers)(int, unsigned *) = nullptr;
    void (*delete_renderbuffers)(int, const unsigned *) = nullptr;
    void (*bind_renderbuffer)(unsigned, unsigned) = nullptr;
    void (*renderbuffer_storage)(unsigned, unsigned, int, int) = nullptr;
    void (*gen_framebuffers)(int, unsigned *) = nullptr;
    void (*delete_framebuffers)(int, const unsigned *) = nullptr;
    void (*bind_framebuffer)(unsigned, unsigned) = nullptr;
    void (*framebuffer_texture_2d)(unsigned, unsigned, unsigned, unsigned, int) = nullptr;
    void (*framebuffer_renderbuffer)(unsigned, unsigned, unsigned, unsigned) = nullptr;
    unsigned (*check_framebuffer_status)(unsigned) = nullptr;
    void (*blit_framebuffer)(int, int, int, int, int, int, int, int, unsigned, unsigned) = nullptr;
    unsigned char (*is_enabled)(unsigned) = nullptr;
    void (*enable)(unsigned) = nullptr;
    void (*disable)(unsigned) = nullptr;
    void *(*fence_sync)(unsigned, unsigned) = nullptr;
    void (*wait_sync)(void *, unsigned, uint64_t) = nullptr;
    void (*delete_sync)(void *) = nullptr;
    void (*flush)() = nullptr;
    /* Timer queries, for the pacing trace only; null where GL has none. */
    void (*gen_queries)(int, unsigned *) = nullptr;
    void (*delete_queries)(int, const unsigned *) = nullptr;
    void (*query_counter)(unsigned, unsigned) = nullptr;
    void (*get_query_object_iv)(unsigned, unsigned, int *) = nullptr;
    void (*get_query_object_ui64v)(unsigned, unsigned, uint64_t *) = nullptr;
    void (*get_integer_64v)(unsigned, int64_t *) = nullptr;

    bool has_timestamps() const noexcept {
        return gen_queries && delete_queries && query_counter && get_query_object_iv &&
               get_query_object_ui64v && get_integer_64v;
    }

    /* Resolves every function through `resolve`; false when one is missing. */
    template <typename Resolve> bool load(Resolve &&resolve) {
        bool complete = true;
        auto take = [&](auto &slot, const char *name) {
            slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(resolve(name));
            complete = complete && slot;
        };
        take(get_integerv, "glGetIntegerv");
        take(gen_textures, "glGenTextures");
        take(delete_textures, "glDeleteTextures");
        take(bind_texture, "glBindTexture");
        take(tex_parameteri, "glTexParameteri");
        take(tex_image_2d, "glTexImage2D");
        take(gen_renderbuffers, "glGenRenderbuffers");
        take(delete_renderbuffers, "glDeleteRenderbuffers");
        take(bind_renderbuffer, "glBindRenderbuffer");
        take(renderbuffer_storage, "glRenderbufferStorage");
        take(gen_framebuffers, "glGenFramebuffers");
        take(delete_framebuffers, "glDeleteFramebuffers");
        take(bind_framebuffer, "glBindFramebuffer");
        take(framebuffer_texture_2d, "glFramebufferTexture2D");
        take(framebuffer_renderbuffer, "glFramebufferRenderbuffer");
        take(check_framebuffer_status, "glCheckFramebufferStatus");
        take(blit_framebuffer, "glBlitFramebuffer");
        take(is_enabled, "glIsEnabled");
        take(enable, "glEnable");
        take(disable, "glDisable");
        take(fence_sync, "glFenceSync");
        take(wait_sync, "glWaitSync");
        take(delete_sync, "glDeleteSync");
        take(flush, "glFlush");
        if (!complete || !pacing::active())
            return complete;
        take(gen_queries, "glGenQueries");
        take(delete_queries, "glDeleteQueries");
        take(query_counter, "glQueryCounter");
        take(get_query_object_iv, "glGetQueryObjectiv");
        take(get_query_object_ui64v, "glGetQueryObjectui64v");
        take(get_integer_64v, "glGetInteger64v");
        return true;
    }
};

void GpuMarks::collect(const GlFunctions &gl) noexcept {
    while (count_) {
        Mark &mark = marks_[first_];
        int available = 0;
        gl.get_query_object_iv(mark.query, gl_query_result_available, &available);
        if (!available)
            return;
        uint64_t gpu_ns = 0;
        gl.get_query_object_ui64v(mark.query, gl_query_result, &gpu_ns);
        pacing::record_at(static_cast<int64_t>(gpu_ns) + mark.offset_ns, mark.event, -1, mark.frame,
                          mark.uncertainty_ns);
        first_ = (first_ + 1) % 32;
        --count_;
    }
}

void GpuMarks::mark(const GlFunctions &gl, const char *event, uint64_t frame) noexcept {
    if (!pacing::active() || !gl.has_timestamps())
        return;
    collect(gl);
    if (count_ == 32) {
        pacing::record("gpu-mark-dropped", -1, frame);
        return;
    }
    Mark &mark = marks_[(first_ + count_) % 32];
    if (!mark.query)
        gl.gen_queries(1, &mark.query);
    int64_t gpu_ns = 0;
    const int64_t before = pacing::now_ns();
    gl.get_integer_64v(gl_timestamp, &gpu_ns);
    const int64_t after = pacing::now_ns();
    gl.query_counter(mark.query, gl_timestamp);
    mark.event = event;
    mark.frame = frame;
    mark.offset_ns = before + (after - before) / 2 - gpu_ns;
    mark.uncertainty_ns = after - before;
    ++count_;
}

void GpuMarks::release(const GlFunctions &gl) noexcept {
    if (!gl.has_timestamps())
        return;
    collect(gl);
    for (auto &mark : marks_)
        if (mark.query)
            gl.delete_queries(1, &mark.query);
    *this = GpuMarks{};
}

namespace {

struct Glx {
    void *gl = library("libGL.so.1");
    void *(*get_proc_address)(const unsigned char *) =
        reinterpret_cast<void *(*)(const unsigned char *)>(symbol(gl, "glXGetProcAddressARB"));
    GlxContext (*get_current_context)() =
        reinterpret_cast<GlxContext (*)()>(symbol(gl, "glXGetCurrentContext"));
    GlxDisplay *(*get_current_display)() =
        reinterpret_cast<GlxDisplay *(*)()>(symbol(gl, "glXGetCurrentDisplay"));
    int (*query_context)(GlxDisplay *, GlxContext, int, int *) =
        reinterpret_cast<int (*)(GlxDisplay *, GlxContext, int, int *)>(symbol(gl,
                                                                               "glXQueryContext"));
    GlxFbConfig *(*choose_fb_config)(GlxDisplay *, int, const int *, int *) =
        reinterpret_cast<GlxFbConfig *(*)(GlxDisplay *, int, const int *, int *)>(
            symbol(gl, "glXChooseFBConfig"));
    int (*make_context_current)(GlxDisplay *, unsigned long, unsigned long, GlxContext) =
        reinterpret_cast<int (*)(GlxDisplay *, unsigned long, unsigned long, GlxContext)>(
            symbol(gl, "glXMakeContextCurrent"));
    void (*destroy_context)(GlxDisplay *, GlxContext) =
        reinterpret_cast<void (*)(GlxDisplay *, GlxContext)>(symbol(gl, "glXDestroyContext"));
    GlxContext (*create_context_attribs)(GlxDisplay *, GlxFbConfig, GlxContext, int, const int *) =
        get_proc_address ? reinterpret_cast<GlxContext (*)(GlxDisplay *, GlxFbConfig, GlxContext,
                                                           int, const int *)>(
                               get_proc_address(reinterpret_cast<const unsigned char *>(
                                   "glXCreateContextAttribsARB")))
                         : nullptr;
    int (*x_free)(void *) = reinterpret_cast<int (*)(void *)>(dlsym(RTLD_DEFAULT, "XFree"));

    bool usable() const {
        return get_proc_address && get_current_context && get_current_display && query_context &&
               choose_fb_config && make_context_current && destroy_context &&
               create_context_attribs && x_free;
    }
};

struct Egl {
    void *egl = library("libEGL.so.1");
    void *(*get_proc_address)(const char *) =
        reinterpret_cast<void *(*)(const char *)>(symbol(egl, "eglGetProcAddress"));
    EglContext (*get_current_context)() =
        reinterpret_cast<EglContext (*)()>(symbol(egl, "eglGetCurrentContext"));
    EglDisplay (*get_current_display)() =
        reinterpret_cast<EglDisplay (*)()>(symbol(egl, "eglGetCurrentDisplay"));
    unsigned (*query_api)() = reinterpret_cast<unsigned (*)()>(symbol(egl, "eglQueryAPI"));
    unsigned (*bind_api)(unsigned) = reinterpret_cast<unsigned (*)(unsigned)>(symbol(egl,
                                                                                     "eglBindAPI"));
    unsigned (*query_context)(EglDisplay, EglContext, int, int *) =
        reinterpret_cast<unsigned (*)(EglDisplay, EglContext, int, int *)>(
            symbol(egl, "eglQueryContext"));
    unsigned (*choose_config)(EglDisplay, const int *, EglConfig *, int, int *) =
        reinterpret_cast<unsigned (*)(EglDisplay, const int *, EglConfig *, int, int *)>(
            symbol(egl, "eglChooseConfig"));
    EglContext (*create_context)(EglDisplay, EglConfig, EglContext, const int *) =
        reinterpret_cast<EglContext (*)(EglDisplay, EglConfig, EglContext, const int *)>(
            symbol(egl, "eglCreateContext"));
    unsigned (*make_current)(EglDisplay, void *, void *, EglContext) =
        reinterpret_cast<unsigned (*)(EglDisplay, void *, void *, EglContext)>(
            symbol(egl, "eglMakeCurrent"));
    unsigned (*destroy_context)(EglDisplay, EglContext) =
        reinterpret_cast<unsigned (*)(EglDisplay, EglContext)>(symbol(egl, "eglDestroyContext"));

    bool usable() const {
        return get_proc_address && get_current_context && get_current_display && query_api &&
               bind_api && query_context && choose_config && create_context && make_current &&
               destroy_context;
    }
};

const Glx &glx() {
    static const Glx loaded;
    return loaded;
}

const Egl &egl() {
    static const Egl loaded;
    return loaded;
}

/* Restores the bindings the image work changes, so the render thread's GL state cache, and GTK's,
 * stay true. */
class BindingsKept {
  public:
    explicit BindingsKept(const GlFunctions &gl) : gl_(gl) {
        gl.get_integerv(gl_texture_binding_2d, &texture_);
        gl.get_integerv(gl_renderbuffer_binding, &renderbuffer_);
        gl.get_integerv(gl_draw_framebuffer_binding, &draw_);
        gl.get_integerv(gl_read_framebuffer_binding, &read_);
    }
    ~BindingsKept() {
        gl_.bind_texture(gl_texture_2d, static_cast<unsigned>(texture_));
        gl_.bind_renderbuffer(gl_renderbuffer, static_cast<unsigned>(renderbuffer_));
        gl_.bind_framebuffer(gl_draw_framebuffer, static_cast<unsigned>(draw_));
        gl_.bind_framebuffer(gl_read_framebuffer, static_cast<unsigned>(read_));
    }
    BindingsKept(const BindingsKept &) = delete;
    BindingsKept &operator=(const BindingsKept &) = delete;

  private:
    const GlFunctions &gl_;
    int texture_ = 0, renderbuffer_ = 0, draw_ = 0, read_ = 0;
};

struct RenderWait {
    void (*task)(void *) = nullptr;
    void *data = nullptr;
    std::mutex mutex;
    std::condition_variable condition;
    bool done = false;
    bool ran = false;
};

void NK_CALL run_render_wait(void *data) {
    auto *wait = static_cast<RenderWait *>(data);
    wait->task(wait->data);
    wait->ran = true;
}

void finish_render_wait(void *data) noexcept {
    auto *wait = static_cast<RenderWait *>(data);
    std::lock_guard lock(wait->mutex);
    wait->done = true;
    wait->condition.notify_all();
}

} // namespace

bool run_on_render_and_wait(void (*task)(void *), void *data) noexcept {
    RenderWait wait;
    wait.task = task;
    wait.data = data;
    if (nk::core::dispatch_to_render(&run_render_wait, &wait, &finish_render_wait, sizeof(wait)) !=
        NK_OK)
        return false;
    std::unique_lock lock(wait.mutex);
    wait.condition.wait(lock, [&] { return wait.done; });
    return wait.ran;
}

std::shared_ptr<RenderContext> RenderContext::create_sharing_current(bool es) {
    std::shared_ptr<RenderContext> created(new RenderContext());
    created->gl_ = std::make_unique<GlFunctions>();
    const auto &e = egl();
    const auto &g = glx();
    if (e.usable() && e.get_current_context()) {
        /* EGL, as GDK uses on Wayland: the same client API, version and profile, with no surface.
         */
        EglDisplay display = e.get_current_display();
        EglContext share = e.get_current_context();
        int config_id = 0, client = 0;
        e.query_context(display, share, egl_config_id, &config_id);
        e.query_context(display, share, egl_context_client_type, &client);
        const int choose[] = {egl_config_id, config_id, egl_none};
        EglConfig config = nullptr;
        int count = 0;
        if (!e.choose_config(display, choose, &config, 1, &count) || count != 1) {
            nk::core::set_error("no EGL configuration matches the GL area's context");
            return nullptr;
        }
        if (!created->gl_->load([&](const char *name) { return e.get_proc_address(name); })) {
            nk::core::set_error("a GL function the render thread needs is unavailable");
            return nullptr;
        }
        int major = 0, minor = 0, profile = 0, flags = 0;
        created->gl_->get_integerv(gl_major_version, &major);
        created->gl_->get_integerv(gl_minor_version, &minor);
        int attributes[9] = {egl_context_major_version,
                             major,
                             egl_context_minor_version,
                             minor,
                             egl_none,
                             egl_none,
                             egl_none,
                             egl_none,
                             egl_none};
        if (static_cast<unsigned>(client) == egl_opengl_api) {
            created->gl_->get_integerv(gl_context_profile_mask, &profile);
            created->gl_->get_integerv(gl_context_flags, &flags);
            attributes[4] = egl_context_opengl_profile_mask;
            attributes[5] = profile ? profile : 1;
            if (flags & 1) {
                attributes[6] = egl_context_opengl_forward_compatible;
                attributes[7] = egl_true;
            }
        }
        const unsigned previous_api = e.query_api();
        e.bind_api(static_cast<unsigned>(client));
        EglContext context = e.create_context(display, config, share, attributes);
        e.bind_api(previous_api);
        if (!context) {
            nk::core::set_error("could not create the render thread's EGL context");
            return nullptr;
        }
        created->kind_ = Kind::Egl;
        created->display_ = display;
        created->context_ = context;
        created->egl_api_ = static_cast<unsigned>(client);
        return created;
    }
    if (!g.usable() || !g.get_current_context()) {
        nk::core::set_error("the GL area's context is neither current GLX nor current EGL");
        return nullptr;
    }
    /* GLX, as GDK uses on X11: the area's framebuffer configuration, version and profile. Made
       current with no drawable, which GL 3.0 and later contexts allow. */
    GlxDisplay *display = g.get_current_display();
    GlxContext share = g.get_current_context();
    int config_id = 0, screen = 0;
    g.query_context(display, share, glx_fbconfig_id, &config_id);
    g.query_context(display, share, glx_screen, &screen);
    const int choose[] = {glx_fbconfig_id, config_id, 0};
    int count = 0;
    GlxFbConfig *configs = g.choose_fb_config(display, screen, choose, &count);
    if (!configs || count < 1) {
        if (configs)
            g.x_free(configs);
        nk::core::set_error("no GLX configuration matches the GL area's context");
        return nullptr;
    }
    GlxFbConfig config = configs[0];
    g.x_free(configs);
    if (!created->gl_->load([&](const char *name) {
            return g.get_proc_address(reinterpret_cast<const unsigned char *>(name));
        })) {
        nk::core::set_error("a GL function the render thread needs is unavailable");
        return nullptr;
    }
    int major = 0, minor = 0, profile = 0, flags = 0;
    created->gl_->get_integerv(gl_major_version, &major);
    created->gl_->get_integerv(gl_minor_version, &minor);
    if (!es) {
        created->gl_->get_integerv(gl_context_profile_mask, &profile);
        created->gl_->get_integerv(gl_context_flags, &flags);
    }
    const int profile_bit =
        es ? glx_context_es_profile_bit
           : (profile & glx_context_core_profile_bit ? glx_context_core_profile_bit
                                                     : glx_context_compatibility_profile_bit);
    const int attributes[] = {glx_context_major_version,
                              major,
                              glx_context_minor_version,
                              minor,
                              glx_context_profile_mask,
                              profile_bit,
                              glx_context_flags,
                              flags & 3,
                              0};
    GlxContext context = g.create_context_attribs(display, config, share, 1, attributes);
    if (!context) {
        nk::core::set_error("could not create the render thread's GLX context");
        return nullptr;
    }
    created->kind_ = Kind::Glx;
    created->display_ = display;
    created->context_ = context;
    return created;
}

RenderContext::~RenderContext() {
    if (!context_)
        return;
    if (kind_ == Kind::Egl)
        egl().destroy_context(display_, context_);
    else
        glx().destroy_context(display_, context_);
}

nk_result RenderContext::make_current() noexcept {
    if (is_current())
        return NK_OK;
    bool made = false;
    if (kind_ == Kind::Egl) {
        egl().bind_api(egl_api_);
        made = egl().make_current(display_, nullptr, nullptr, context_) != 0;
    } else {
        made = glx().make_context_current(display_, 0, 0, context_) != 0;
    }
    if (!made) {
        nk::core::set_error("could not make the render thread's GL context current");
        return NK_ERROR_UNKNOWN;
    }
    return NK_OK;
}

void RenderContext::release_current() noexcept {
    if (kind_ == Kind::Egl)
        egl().make_current(display_, nullptr, nullptr, nullptr);
    else
        glx().make_context_current(display_, 0, 0, nullptr);
}

bool RenderContext::is_current() const noexcept {
    return kind_ == Kind::Egl ? egl().get_current_context() == context_
                              : glx().get_current_context() == context_;
}

namespace {

struct CreateImages {
    OffscreenFrames *frames = nullptr;
    nk_result result = NK_OK;
};

} // namespace

std::shared_ptr<OffscreenFrames> OffscreenFrames::create(std::shared_ptr<RenderContext> context) {
    std::shared_ptr<OffscreenFrames> created(new OffscreenFrames(std::move(context)));
    CreateImages work;
    work.frames = created.get();
    const bool ran = run_on_render_and_wait(
        [](void *data) {
            auto &work = *static_cast<CreateImages *>(data);
            auto &frames = *work.frames;
            work.result = frames.context_->make_current();
            if (work.result != NK_OK)
                return;
            const auto &gl = frames.context_->gl();
            BindingsKept kept(gl);
            for (auto &image : frames.images_) {
                gl.gen_textures(1, &image.texture);
                gl.bind_texture(gl_texture_2d, image.texture);
                gl.tex_parameteri(gl_texture_2d, gl_texture_min_filter,
                                  static_cast<int>(gl_nearest));
                gl.tex_parameteri(gl_texture_2d, gl_texture_mag_filter,
                                  static_cast<int>(gl_nearest));
                gl.gen_renderbuffers(1, &image.depth_stencil);
                gl.gen_framebuffers(1, &image.framebuffer);
            }
        },
        &work);
    if (!ran) {
        nk::core::set_error("the render executor is not running");
        return nullptr;
    }
    if (work.result != NK_OK)
        return nullptr;
    return created;
}

OffscreenFrames::~OffscreenFrames() = default;

void OffscreenFrames::describe_target(nk_surface_frame_target &target, int32_t width,
                                      int32_t height) {
    std::lock_guard lock(mutex_);
    const Image &image = images_[shown_ == 0 ? 1 : 0];
    target.width = width;
    target.height = height;
    target.native_target = image.framebuffer;
    target.native_depth_stencil_target = image.depth_stencil;
    target.native_context = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(context_.get()));
    target.native_present_target = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(this));
}

OffscreenFrames::Image *OffscreenFrames::image_for(const nk_surface_frame_target &target) noexcept {
    for (auto &image : images_)
        if (target.native_target && image.framebuffer == target.native_target)
            return &image;
    return nullptr;
}

nk_result OffscreenFrames::bind(const nk_surface_frame_target &target) noexcept {
    if (const auto made = context_->make_current(); made != NK_OK)
        return made;
    Image *image = image_for(target);
    if (!image)
        return NK_OK;
    const auto &gl = context_->gl();
    pacing::record("bind", -1, target.frame, image == &images_[0] ? 0 : 1);
    {
        std::lock_guard lock(mutex_);
        if (image->copied) {
            gl.wait_sync(image->copied, 0, gl_timeout_ignored);
            gl.delete_sync(image->copied);
            image->copied = nullptr;
        }
        if (image->drawn) {
            gl.delete_sync(image->drawn);
            image->drawn = nullptr;
        }
        image->frame = NK_INVALID_HANDLE;
    }
    render_marks_.mark(gl, "gpu-begin", target.frame);
    if (image->width == target.width && image->height == target.height)
        return NK_OK;
    BindingsKept kept(gl);
    gl.bind_texture(gl_texture_2d, image->texture);
    gl.tex_image_2d(gl_texture_2d, 0, static_cast<int>(gl_rgba8), target.width, target.height, 0,
                    gl_rgba, gl_unsigned_byte, nullptr);
    gl.bind_renderbuffer(gl_renderbuffer, image->depth_stencil);
    gl.renderbuffer_storage(gl_renderbuffer, gl_depth24_stencil8, target.width, target.height);
    gl.bind_framebuffer(gl_framebuffer, image->framebuffer);
    gl.framebuffer_texture_2d(gl_framebuffer, gl_color_attachment0, gl_texture_2d, image->texture,
                              0);
    gl.framebuffer_renderbuffer(gl_framebuffer, gl_depth_stencil_attachment, gl_renderbuffer,
                                image->depth_stencil);
    if (gl.check_framebuffer_status(gl_framebuffer) != gl_framebuffer_complete) {
        nk::core::set_error("the render thread's offscreen framebuffer is incomplete");
        return NK_ERROR_UNKNOWN;
    }
    image->width = target.width;
    image->height = target.height;
    return NK_OK;
}

nk_result OffscreenFrames::submit(const nk_surface_frame_target &target) noexcept {
    Image *image = image_for(target);
    if (!image) {
        nk::core::set_error("the frame target names no offscreen image");
        return NK_ERROR_INVALID_ARGUMENT;
    }
    const auto &gl = context_->gl();
    render_marks_.mark(gl, "gpu-end", target.frame);
    void *drawn = gl.fence_sync(gl_sync_gpu_commands_complete, 0);
    /* The fence must reach the GPU before another context can wait for it. */
    gl.flush();
    /* Stamped before the UI thread can see the image: waking it can cost this thread its core. */
    const int64_t submitted_at = pacing::active() ? pacing::now_ns() : 0;
    uint64_t sequence = 0;
    {
        std::lock_guard lock(mutex_);
        image->drawn = drawn;
        image->frame = target.frame;
        last_submitted_ = (image == &images_[0]) ? 0 : 1;
        sequence = ++submit_seq_;
    }
    submitted_cv_.notify_all();
    pacing::record_at(submitted_at, "submit", -1, target.frame, static_cast<int64_t>(sequence),
                      image == &images_[0] ? 0 : 1);
    return NK_OK;
}

uint64_t OffscreenFrames::submit_sequence() noexcept {
    std::lock_guard lock(mutex_);
    return submit_seq_;
}

bool OffscreenFrames::shown_matches_size(int32_t width, int32_t height) noexcept {
    std::lock_guard lock(mutex_);
    if (shown_ < 0 || width <= 0 || height <= 0)
        return false;
    const Image &image = images_[shown_];
    return image.drawn != nullptr && image.width == width && image.height == height;
}

bool OffscreenFrames::wait_and_show_submitted(uint64_t after_seq,
                                              std::chrono::milliseconds timeout) noexcept {
    std::unique_lock lock(mutex_);
    if (!submitted_cv_.wait_for(lock, timeout, [&] { return submit_seq_ != after_seq; }))
        return false;
    if (last_submitted_ >= 0 && images_[last_submitted_].drawn) {
        shown_ = last_submitted_;
        return true;
    }
    return false;
}

bool OffscreenFrames::show(nk_surface_frame frame) noexcept {
    std::lock_guard lock(mutex_);
    if (shown_ >= 0 && images_[shown_].frame == frame)
        return false;
    for (int i = 0; i < 2; ++i)
        if (images_[i].frame == frame && images_[i].drawn) {
            shown_ = i;
            return true;
        }
    return false;
}

void OffscreenFrames::copy_shown_into_current_framebuffer(int32_t target_width,
                                                          int32_t target_height) noexcept {
    std::lock_guard lock(mutex_);
    if (shown_ < 0 || target_width <= 0 || target_height <= 0)
        return;
    Image &image = images_[shown_];
    if (!image.drawn || !image.width || !image.height)
        return;
    const auto &gl = context_->gl();
    gl.wait_sync(image.drawn, 0, gl_timeout_ignored);
    int draw = 0;
    gl.get_integerv(gl_draw_framebuffer_binding, &draw);
    {
        BindingsKept kept(gl);
        if (!copy_framebuffer_)
            gl.gen_framebuffers(1, &copy_framebuffer_);
        gl.bind_framebuffer(gl_read_framebuffer, copy_framebuffer_);
        gl.framebuffer_texture_2d(gl_read_framebuffer, gl_color_attachment0, gl_texture_2d,
                                  image.texture, 0);
        gl.bind_framebuffer(gl_draw_framebuffer, static_cast<unsigned>(draw));
        const bool scissor = gl.is_enabled(gl_scissor_test) != 0;
        if (scissor)
            gl.disable(gl_scissor_test);
        if (image.width == target_width && image.height == target_height) {
            gl.blit_framebuffer(0, 0, image.width, image.height, 0, 0, target_width, target_height,
                                gl_color_buffer_bit, gl_nearest);
        } else {
            // Anchor the previous frame at the top-left (OpenGL y=0 is bottom-left) and extend its
            // edge texels into any newly exposed right/bottom strips so uninitialized framebuffer
            // memory is never visible during live resize.
            const int32_t copy_w = image.width < target_width ? image.width : target_width;
            const int32_t copy_h = image.height < target_height ? image.height : target_height;
            const int32_t src_y0 = image.height - copy_h;
            const int32_t dst_y0 = target_height - copy_h;
            gl.blit_framebuffer(0, src_y0, copy_w, image.height, 0, dst_y0, copy_w, target_height,
                                gl_color_buffer_bit, gl_nearest);
            if (target_width > copy_w) {
                gl.blit_framebuffer(image.width - 1, src_y0, image.width, image.height, copy_w,
                                    dst_y0, target_width, target_height, gl_color_buffer_bit,
                                    gl_nearest);
            }
            if (target_height > copy_h) {
                gl.blit_framebuffer(0, 0, copy_w, 1, 0, 0, copy_w, dst_y0, gl_color_buffer_bit,
                                    gl_nearest);
            }
            if (target_width > copy_w && target_height > copy_h) {
                gl.blit_framebuffer(image.width - 1, 0, image.width, 1, copy_w, 0, target_width,
                                    dst_y0, gl_color_buffer_bit, gl_nearest);
            }
        }
        if (scissor)
            gl.enable(gl_scissor_test);
        gl.framebuffer_texture_2d(gl_read_framebuffer, gl_color_attachment0, gl_texture_2d, 0, 0);
    }
    if (image.copied)
        gl.delete_sync(image.copied);
    area_marks_.mark(gl, "gpu-copy-end", image.frame);
    image.copied = gl.fence_sync(gl_sync_gpu_commands_complete, 0);
    gl.flush();
    pacing::record("copy", -1, image.frame, shown_,
                   image.width == target_width && image.height == target_height);
}

void OffscreenFrames::release_render_objects() noexcept {
    if (context_->make_current() != NK_OK)
        return;
    const auto &gl = context_->gl();
    std::lock_guard lock(mutex_);
    render_marks_.release(gl);
    for (auto &image : images_) {
        if (image.drawn)
            gl.delete_sync(image.drawn);
        if (image.copied)
            gl.delete_sync(image.copied);
        gl.delete_framebuffers(1, &image.framebuffer);
        gl.delete_renderbuffers(1, &image.depth_stencil);
        gl.delete_textures(1, &image.texture);
        image = Image{};
    }
    shown_ = -1;
    last_submitted_ = -1;
}

void OffscreenFrames::release_area_objects() noexcept {
    std::lock_guard lock(mutex_);
    area_marks_.release(context_->gl());
    if (copy_framebuffer_)
        context_->gl().delete_framebuffers(1, &copy_framebuffer_);
    copy_framebuffer_ = 0;
}

} // namespace nk::gtk
