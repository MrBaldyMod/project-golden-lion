# Anti-aliasing

`smaa` in settings.toml (default on); PC Options > Graphics > Anti-aliasing (Off / SMAA). `src/common/smaa.cpp`,
called from the renderer extension in `widescreen.cpp` after the lighting. D3D12 only, as every extension is.

- **What:** the reference SMAA 1x from `third_party/smaa` (MIT, unchanged), preset high, luma edge detection. Three
  full screen passes at the frame's size: edges (R8G8, cleared each frame; the pass discards where there is none),
  blending weights (R8G8B8A8, with the precomputed area and search textures uploaded once), then the frame blended
  along the edges, read from a copy of itself (`Context::Feedback`) and written back over it.
- **When:** in play only (`widescreen::InPlay`), at the frame's first 2D draw (pretransformed, no depth test) after
  a 3D draw with depth into the frame. That is after the world and the first-person weapon, before the HUD, the
  scope mask, a cutscene's bars or the pause screen, so text and the HUD are not softened. The lighting passes run
  before it. A frame with no 2D draw after its world gets none; the front end gets none.
- **Shader:** CMake embeds `SMAA.hlsl` as bytes (`kSmaaHlsl`, `smaa_hlsl.h`: past the compiler's string literal
  limit); `smaa.cpp` puts its own macros before it (`SMAA_CUSTOM_SL`: the pass samplers s0 linear, s1 point) and
  the entry points after it. The file has Latin-1 bytes in comments; the HLSL compiler takes them.
- **Not done:** no temporal part (SMAA T2x / TAA: shimmer in motion stays), no stencil to skip edge-less pixels in the
  weights pass, the blend in gamma space (no sRGB views).
