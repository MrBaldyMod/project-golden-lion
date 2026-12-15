#pragma once
// Anti-aliasing (docs/antialiasing.md). SMAA: the reference SMAA 1x (third_party/smaa) run by the renderer extension
// on each frame in play, after the world and the first-person weapon and before the HUD, so text and the HUD stay
// sharp. TAA on top of it: each frame's 3D shifted by a different fraction of a pixel (Extension::Jitter), blended
// with the frames before it as they would be seen now (reprojected by the view x projection and the world's depth),
// then sharpened. D3D12 only, as every extension is.
#include <cstdint>

namespace gpu {
class Context;
struct State;
struct Target;
}  // namespace gpu

namespace smaa {

extern bool g_enabled;      // smaa in settings.toml (PC Options > Graphics > Anti-aliasing), default off
extern bool g_taa;          // taa in settings.toml: TAA after SMAA (needs smaa on)
extern uint32_t g_sharpen;  // taa_sharpen in settings.toml: percent, 0 to 100, after TAA

// any thread: TAA is on, so the lighting tracks each frame's view x projection for it
bool TracksView();

// render thread, from the extension (widescreen.cpp), after lighting's: each draw's targets are bound; true binds
// them again
bool Bound(gpu::Context& c, const gpu::State& s, gpu::Target* rt, gpu::Target* ds, bool pretransformed);
// render thread, from the extension, after lighting's: a clear (D3DCLEAR flags) is about to run
void Clearing(gpu::Context& c, const gpu::State& s, uint32_t flags);
// render thread, from the extension: a draw's sub-pixel shift (Extension::Jitter)
void Jitter(bool pretransformed, const gpu::Target* rt, float* jitter);
// render thread, from the extension: the targets were dropped (our own go too)
void Reset(gpu::Context& c);
// render thread: a frame with draws was presented
void FrameDone();

}  // namespace smaa
