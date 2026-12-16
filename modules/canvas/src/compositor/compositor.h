#ifndef NATIVEKIT_CANVAS_COMPOSITOR_H
#define NATIVEKIT_CANVAS_COMPOSITOR_H

#include "canvas_internal_api.h"
#include "compositor/render_plan.h"

#include <cstdint>

namespace nkcanvas {

struct CompositorError {
    uint32_t command_index = 0;
    const char *message = nullptr;
};

class NKCANVAS_INTERNAL_API Compositor {
  public:
    bool compile(const DisplayList &display_list, ResourceId main_target, RenderPlan &plan,
                 CompositorError *error = nullptr);

  private:
    ResourceId allocate_transient_target();
    uint16_t next_target_slot_ = 0x8000;
};

using CompileDisplayListHook = bool (*)(const DisplayList &, ResourceId, RenderPlan &,
                                        CompositorError *);
extern CompileDisplayListHook compile_display_list_hook;
void register_compositor_compile_hook();

} // namespace nkcanvas

#endif
