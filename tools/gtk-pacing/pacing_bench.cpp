/*
 * A small GTK window whose frames have chosen costs: wall time in the UI callback, wall time on the
 * render thread before drawing, and fragment work on the GPU. It drives the same path as an
 * application (frame callback, acquire, queued step, fence, copy in the area's render signal), so
 * a trace of it shows how NativeKit schedules those costs. It measures nothing itself: run it with
 * NK_GTK_PACING_TRACE set and read the trace with analyze.py.
 */

#include "core/frame_backend.hpp"
#include "nativekit.h"
#include "nativekit_graphics.h"
#include "nativekit_time.h"
#include "nativekit_window.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>

namespace {
using Clock = std::chrono::steady_clock;

struct Options {
    int width = 1320, height = 900, frames = 120, warmup = 22, drain = 8;
    double ui_ms = 2, render_ms = 2, spike_ms = 0;
    int spike_every = 0, gpu_loops = 0, resize_every = 0, overlap_every = 0;
    bool on_demand = false;
} options;

struct State {
    nk_window window = NK_INVALID_HANDLE;
    nk_surface surface = NK_INVALID_HANDLE;
    int callbacks = 0;
    int target_width = 0, target_height = 0;
    bool failed = false;
    /* Render thread only. */
    unsigned program = 0, vertex_array = 0;
} state;

void spin(double milliseconds) {
    const auto end = Clock::now() + std::chrono::duration<double, std::milli>(milliseconds);
    while (Clock::now() < end) {
    }
}

unsigned compile(unsigned kind, const char *source) {
    const unsigned shader = glCreateShader(kind);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    int ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        std::fprintf(stderr, "shader: %s\n", log);
        state.failed = true;
    }
    return shader;
}

void create_program() {
    const unsigned vertex =
        compile(GL_VERTEX_SHADER, "#version 330\nvoid main(){vec2 p=vec2(gl_VertexID==1?3:-1,"
                                  "gl_VertexID==2?3:-1);gl_Position=vec4(p,0,1);}");
    const unsigned fragment = compile(
        GL_FRAGMENT_SHADER, "#version 330\nuniform int loops;uniform int frame;out vec4 color;\n"
                            "void main(){float v=gl_FragCoord.x*0.001;\n"
                            "for(int i=0;i<loops;++i)v=fract(sin(v)*43758.5453+float(i));\n"
                            "bool bar=int(gl_FragCoord.x)/20==frame%60;\n"
                            "color=vec4(bar?1.0:0.1,0.2+v*0.001,0.3,1);}");
    state.program = glCreateProgram();
    glAttachShader(state.program, vertex);
    glAttachShader(state.program, fragment);
    glLinkProgram(state.program);
    glGenVertexArrays(1, &state.vertex_array);
    std::printf("{\"renderer\":\"%s\",\"version\":\"%s\"}\n", glGetString(GL_RENDERER),
                glGetString(GL_VERSION));
}

struct Work {
    int frame;
};

nk_result NK_CALL draw(void *data, const nk_surface_frame_target *target) {
    const auto *work = static_cast<Work *>(data);
    if (!state.program)
        create_program();
    const bool spike = options.spike_every && work->frame % options.spike_every == 0;
    spin(options.render_ms + (spike ? options.spike_ms : 0));
    glBindFramebuffer(GL_FRAMEBUFFER, static_cast<unsigned>(target->native_target));
    glViewport(0, 0, target->width, target->height);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glUseProgram(state.program);
    glUniform1i(glGetUniformLocation(state.program, "loops"), options.gpu_loops);
    glUniform1i(glGetUniformLocation(state.program, "frame"), work->frame);
    glBindVertexArray(state.vertex_array);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    if (const auto result = nk_frame_backend_submit(target); result != NK_OK)
        return result;
    nk::core::mark_frame_render_submitted(target->frame);
    return NK_OK;
}

void NK_CALL release(void *data) {
    delete static_cast<Work *>(data);
}

void NK_CALL on_frame(nk_surface surface, int32_t width, int32_t height, void *) {
    ++state.callbacks;
    state.target_width = width;
    state.target_height = height;
    if (options.on_demand)
        nk_surface_request_frame(surface);
    if (options.overlap_every && state.callbacks % options.overlap_every == 0)
        nk_surface_set_frame_overlap(surface, (state.callbacks / options.overlap_every) % 2);
    spin(options.ui_ms);
    nk_surface_frame_target target{};
    target.struct_size = sizeof(target);
    nk_surface_frame frame = NK_INVALID_HANDLE;
    nk_surface_frame_step step = NK_INVALID_HANDLE;
    auto *work = new Work{state.callbacks};
    if (nk_surface_acquire_frame(surface, &frame, &target) != NK_OK ||
        nk_surface_frame_step_create(draw, release, work, &step) != NK_OK ||
        nk_surface_frame_submit(frame, &step, 1) != NK_OK) {
        std::fprintf(stderr, "frame %d: %s\n", state.callbacks, nk_last_error());
        state.failed = true;
    }
    if (options.resize_every && state.callbacks % options.resize_every == 0) {
        const int grown = (state.callbacks / options.resize_every) % 2 ? 40 : 0;
        nk_window_set_bounds(state.window, 100, 100, options.width + grown, options.height + grown);
    }
}

bool parse(int argc, char **argv) {
    for (int i = 1; i + 1 < argc; i += 2) {
        const char *name = argv[i], *value = argv[i + 1];
        struct {
            const char *name;
            int *target;
        } const integers[] = {{"--width", &options.width},
                              {"--height", &options.height},
                              {"--frames", &options.frames},
                              {"--warmup", &options.warmup},
                              {"--spike-every", &options.spike_every},
                              {"--gpu-loops", &options.gpu_loops},
                              {"--overlap-every", &options.overlap_every},
                              {"--resize-every", &options.resize_every}};
        struct {
            const char *name;
            double *target;
        } const reals[] = {{"--ui-ms", &options.ui_ms},
                           {"--render-ms", &options.render_ms},
                           {"--spike-ms", &options.spike_ms}};
        bool known = false;
        for (const auto &entry : integers)
            if (!std::strcmp(name, entry.name)) {
                *entry.target = std::atoi(value);
                known = true;
            }
        for (const auto &entry : reals)
            if (!std::strcmp(name, entry.name)) {
                *entry.target = std::atof(value);
                known = true;
            }
        if (!std::strcmp(name, "--on-demand")) {
            options.on_demand = std::atoi(value) != 0;
            known = true;
        }
        if (!known) {
            std::fprintf(stderr, "unknown option %s\n", name);
            return false;
        }
    }
    return argc % 2 == 1;
}
} // namespace

int main(int argc, char **argv) {
    if (!parse(argc, argv))
        return 2;
    nk_init_options init{};
    init.struct_size = sizeof(init);
    init.api_version = NK_API_VERSION;
    if (nk_init(&init) != NK_OK) {
        std::fprintf(stderr, "init: %s\n", nk_last_error());
        return 1;
    }
    nk_window_options window{};
    window.struct_size = sizeof(window);
    window.width = options.width;
    window.height = options.height;
    window.flags = NK_WINDOW_RESIZABLE;
    window.title = "NativeKit GTK pacing";
    nk_surface_options surface{};
    surface.struct_size = sizeof(surface);
    surface.api = NK_GRAPHICS_OPENGL;
    surface.major_version = 3;
    surface.minor_version = 3;
    surface.width = options.width;
    surface.height = options.height;
    if (nk_window_create(&window, &state.window) != NK_OK ||
        nk_surface_create(state.window, &surface, &state.surface) != NK_OK ||
        nk_surface_set_frame_mode(state.surface, options.on_demand
                                                     ? NK_SURFACE_FRAME_ON_DEMAND
                                                     : NK_SURFACE_FRAME_CONTINUOUS) != NK_OK ||
        nk_surface_set_frame_callback(state.surface, on_frame, nullptr) != NK_OK ||
        nk_surface_request_frame(state.surface) != NK_OK) {
        std::fprintf(stderr, "setup: %s\n", nk_last_error());
        return 1;
    }
    const int wanted = options.warmup + options.frames + options.drain;
    const auto deadline = Clock::now() + std::chrono::seconds(60);
    while (state.callbacks < wanted && !state.failed && Clock::now() < deadline) {
        nk_event event{};
        event.struct_size = sizeof(event);
        if (nk_poll_event(&event) != NK_OK)
            break;
        const bool idle = event.kind == NK_EVENT_NONE;
        if (event.kind == NK_EVENT_WINDOW_RESIZE && event.source == state.window &&
            event.data_size >= sizeof(nk_window_resize_event)) {
            const auto *size = static_cast<const nk_window_resize_event *>(event.data);
            nk_surface_set_bounds(state.surface, 0, 0, size->width, size->height);
        }
        nk_event_release(&event);
        if (idle)
            nk_wait_events_timeout(0.1);
    }
    std::printf("{\"callbacks\":%d,\"width\":%d,\"height\":%d}\n", state.callbacks,
                state.target_width, state.target_height);
    nk_surface_set_frame_callback(state.surface, nullptr, nullptr);
    nk_surface_destroy(state.surface);
    nk_window_destroy(state.window);
    nk_shutdown();
    return state.failed || state.callbacks < wanted ? 1 : 0;
}
