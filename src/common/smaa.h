#pragma once
// SMAA anti-aliasing (docs/antialiasing.md): the reference SMAA 1x (third_party/smaa) run by the renderer extension
// on each frame in play, after the world and the first-person weapon and before the HUD, so text and the HUD stay
// sharp. D3D12 only, as every extension is.

namespace gpu {
class Context;
struct State;
struct Target;
}  // namespace gpu

namespace smaa {

extern bool g_enabled;  // smaa in settings.toml (PC Options > Graphics > Anti-aliasing)

// render thread, from the extension (widescreen.cpp), after lighting's: each draw's targets are bound; true binds
// them again
bool Bound(gpu::Context& c, const gpu::State& s, gpu::Target* rt, gpu::Target* ds, bool pretransformed);
// render thread, from the extension: the targets were dropped (our own go too)
void Reset(gpu::Context& c);
// render thread: a frame with draws was presented
void FrameDone();

}  // namespace smaa
