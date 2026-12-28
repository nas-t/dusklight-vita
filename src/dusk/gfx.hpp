#pragma once

#if TARGET_VITA
// No WebGPU and no graphics mods on the Vita: the render stages of the mod service do nothing.
enum GfxStage {
    GFX_STAGE_SCENE_AFTER_TERRAIN = 0,
    GFX_STAGE_FRAME_BEFORE_HUD = 1,
    GFX_STAGE_FRAME_AFTER_HUD = 2,
    GFX_STAGE_SCENE_BEGIN = 3,
    GFX_STAGE_SCENE_AFTER_OPAQUE = 4,
};
class view_class;
class view_port_class;

namespace dusk::mods {
inline void gfx_run_stage(GfxStage, const view_class* = nullptr, const view_port_class* = nullptr) {}
}  // namespace dusk::mods
#else
#include "mods/svc/gfx.h"

namespace dusk::mods {

void gfx_run_stage(GfxStage stage, const view_class* gameView = nullptr,
    const view_port_class* gameViewport = nullptr);

}  // namespace dusk::mods
#endif
