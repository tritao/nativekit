#pragma once

/*
 * GTK rendering on a dedicated render thread (ADR 0017), the default (nk_render_thread).
 *
 * A GtkGLArea's context is GTK's: it is current only on the main thread, inside the area's render
 * signal, and the area shows its framebuffer when that signal returns. So the render thread draws
 * elsewhere: each graphics device gets a GL context of its own that shares objects with the area's,
 * current only on the render thread, and each surface two offscreen images in that share group. A
 * frame draws into the image the area is not showing, fences it, and once the frame completes on
 * the platform thread the area's next render signal copies that image into its framebuffer. A fence
 * after the copy keeps the render thread from drawing into an image the copy still reads.
 */

#include "nativekit_graphics.h"

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>

namespace nk::gtk {

struct GlFunctions;

/**
 * GPU timestamps for the pacing trace: `mark` queues a timestamp in the current context's command
 * stream and writes the earlier ones that arrived, without waiting for the GPU. Used on one thread
 * with one context current; does nothing unless the trace is active and GL has timer queries.
 */
class GpuMarks {
  public:
    void mark(const GlFunctions &gl, const char *event, uint64_t frame) noexcept;
    /** Deletes the queries; the context `mark` used must be current. */
    void release(const GlFunctions &gl) noexcept;

  private:
    struct Mark {
        unsigned query = 0;
        const char *event = nullptr;
        uint64_t frame = 0;
        /* Added to a GPU timestamp to give monotonic time, and how long reading both took. */
        int64_t offset_ns = 0;
        int64_t uncertainty_ns = 0;
    };
    void collect(const GlFunctions &gl) noexcept;
    Mark marks_[32];
    unsigned first_ = 0;
    unsigned count_ = 0;
};

/**
 * The render thread's GL context for one graphics device. Created on the main thread while the
 * area's context is current, so it shares that context's objects and copies its version and profile
 * (GLX on X11, EGL on Wayland); made current only on the render thread, with no drawable.
 */
class RenderContext {
  public:
    /** A context sharing the current one's objects, OpenGL ES when `es`, or null with the error
     * set. */
    static std::shared_ptr<RenderContext> create_sharing_current(bool es);
    ~RenderContext();
    RenderContext(const RenderContext &) = delete;
    RenderContext &operator=(const RenderContext &) = delete;

    /** Makes the context current on the calling thread. */
    nk_result make_current() noexcept;
    /** Leaves the calling thread without a current context. */
    void release_current() noexcept;
    /** Whether the context is current on the calling thread. */
    bool is_current() const noexcept;
    const GlFunctions &gl() const noexcept { return *gl_; }

  private:
    RenderContext() = default;
    enum class Kind { Glx, Egl } kind_ = Kind::Glx;
    void *display_ = nullptr;
    void *context_ = nullptr;
    unsigned egl_api_ = 0;
    std::unique_ptr<GlFunctions> gl_;
};

/**
 * The two images one surface's frames are drawn into on the render thread, and what the platform
 * thread shows of them. The framebuffers belong to the render context; the textures are shared, so
 * the area's context reads them.
 */
class OffscreenFrames {
  public:
    /** Creates the images' objects in `context`, on the render thread; null with the error set on
     * failure. */
    static std::shared_ptr<OffscreenFrames> create(std::shared_ptr<RenderContext> context);
    ~OffscreenFrames();

    /** The render context the images belong to. */
    RenderContext &context() const noexcept { return *context_; }

    /**
     * Fills `target` for a frame of `width` x `height`: the render context, and the framebuffer and
     * depth-stencil buffer of the image the area is not showing. Platform thread.
     */
    void describe_target(nk_surface_frame_target &target, int32_t width, int32_t height);

    /**
     * Makes the render context current and readies the image `target` names for drawing: sized to
     * the target, and no longer read by an earlier copy. A target naming no image only makes the
     * context current. Render thread.
     */
    nk_result bind(const nk_surface_frame_target &target) noexcept;

    /** Fences the drawing of `target`'s image, so the copy that shows it waits for it. Render
     * thread. */
    nk_result submit(const nk_surface_frame_target &target) noexcept;

    /**
     * Shows the image of `frame` when its drawing was submitted: the area copies it at its next
     * render signal. Returns whether there is a new image to show. Platform thread.
     */
    bool show(nk_surface_frame frame) noexcept;

    /** Monotonic counter incremented each time the render thread submits a frame. */
    uint64_t submit_sequence() noexcept;

    /** Whether the currently shown image exists and matches `width` × `height`. Platform thread. */
    bool shown_matches_size(int32_t width, int32_t height) noexcept;

    /**
     * Waits up to `timeout` for a render-thread submit newer than `after_seq`, and promotes that
     * submitted image to `shown_` so the caller can blit it in the same GTK render pass. Returns
     * true when a newer frame was promoted. Platform thread.
     */
    bool wait_and_show_submitted(uint64_t after_seq, std::chrono::milliseconds timeout) noexcept;

    /**
     * Copies the image shown into the area's framebuffer (`target_width` × `target_height` pixels),
     * bound and current in the area's render signal, and fences the copy. When the area grew since
     * the last completed frame, anchors the image at the top-left and extends its edges across the
     * newly exposed strips so uninitialized framebuffer memory is never shown. Does nothing before
     * a frame was shown. Platform thread.
     */
    void copy_shown_into_current_framebuffer(int32_t target_width, int32_t target_height) noexcept;

    /** Deletes the images' objects of the render context; render thread, or the main thread once it
     * has stopped. */
    void release_render_objects() noexcept;
    /** Deletes the objects of the area's context the copy made; main thread, with the area's
     * context current. */
    void release_area_objects() noexcept;

  private:
    struct Image {
        unsigned texture = 0;
        unsigned depth_stencil = 0;
        unsigned framebuffer = 0;
        int32_t width = 0;
        int32_t height = 0;
        /* The fence after this image's drawing, waited by the copy that shows it. */
        void *drawn = nullptr;
        /* The fence after the last copy of this image, waited before drawing into it again. */
        void *copied = nullptr;
        /* The frame drawn into it, once its drawing was fenced. */
        nk_surface_frame frame = NK_INVALID_HANDLE;
    };
    explicit OffscreenFrames(std::shared_ptr<RenderContext> context)
        : context_(std::move(context)) {}
    Image *image_for(const nk_surface_frame_target &target) noexcept;

    std::shared_ptr<RenderContext> context_;
    std::mutex mutex_;
    std::condition_variable submitted_cv_;
    Image images_[2];
    /* The image the area shows, or -1 before the first frame. */
    int shown_ = -1;
    /* The image most recently submitted by the render thread, or -1. */
    int last_submitted_ = -1;
    uint64_t submit_seq_ = 0;
    /* The read framebuffer of the area's context the copy reads images through. */
    unsigned copy_framebuffer_ = 0;
    GpuMarks render_marks_;
    GpuMarks area_marks_;
};

/**
 * Runs `task` on the render executor and waits for it. Returns false when the executor takes no
 * work (it is stopping or stopped); the task did not run then.
 */
bool run_on_render_and_wait(void (*task)(void *), void *data) noexcept;

} // namespace nk::gtk
