#pragma once
// Lighting (docs/PLAN.md M12). Our own lighting on top of the game's baked look, as passes the renderer extension runs
// between draws. Step 1, the groundwork: in play, each frame's view x projection is taken from the world's draws and
// the world's depth is read where the HUD starts, so a pass can rebuild every pixel's world position and normal.
// The check view (dev build, F4) shows them.
#include <cstdint>

namespace gpu {
class Context;
struct State;
struct Target;
}  // namespace gpu

namespace lighting {

// the check view: 0 off, else one of these drawn over the world before the HUD
enum CheckView : int { kOff = 0, kGrid, kNormals, kDepth, kCheckViews };
extern int g_check_view;  // any thread; the render thread reads it once a frame
const char* CheckViewName(int view);

// render thread, from the extension (widescreen.cpp): each draw's targets are bound; true binds them again
bool Bound(gpu::Context& c, const gpu::State& s, gpu::Target* rt, gpu::Target* ds, bool pretransformed);
// render thread, from the extension: a clear (D3DCLEAR flags) is about to run
void Clearing(gpu::Context& c, const gpu::State& s, uint32_t flags);
// render thread: a frame with draws was presented
void FrameDone();

// the last frame's numbers, for the dev overlay
struct Stats {
    uint32_t world_draws;  // world draws by a vertex program, whose c0..c3 were looked at
    uint32_t matched;      // of those, how many had the chosen view x projection
    uint32_t passes;       // check view passes run
    bool ran;              // the frame's pass ran (in play, world depth found, the HUD reached)
};
Stats LastStats();

}  // namespace lighting
