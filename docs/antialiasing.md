# Anti-aliasing

`smaa` and `taa` in settings.toml (both default off: the player's choice); PC Options > Graphics > Anti-aliasing (Off / SMAA /
SMAA + TAA), and Sharpening under it (`taa_sharpen`, 0-100%, default 50, TAA only). `src/common/smaa.cpp`, called
from the renderer extension in `widescreen.cpp` after the lighting. D3D12 only, as every extension is.

## SMAA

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
- **Not done:** no stencil to skip edge-less pixels in the weights pass, the blend in gamma space (no sRGB views).

## TAA

SMAA alone sees one frame: an edge that lands a little differently each frame flickers (shimmer). TAA shifts each
frame's 3D by a different fraction of a pixel and blends it with the frames before it.

- **Jitter:** 8 offsets in turn (Halton 2, 3, within half a pixel of the frame's own pixels), given to every draw into
  the frame in play that is not pretransformed (the sky, the world, the weapon), until the passes run; the HUD and 2D
  are not shifted. SDK hook `Extension::Jitter` (sdk/LOCAL_CHANGES.md): `DrawConstants::jitter`, added to the clip x
  and y times w in both vertex epilogues.
- **Motion:** at the depth clear before the weapon (the world's depth whole; in a cutscene at the first 2D draw),
  each pixel's world point from the depth through the frame's view x projection (`lighting::FrameView`, the most
  common c0..c3 of the world draws, tracked while TAA is on even with the lighting off), then through the last
  frame's: the uv offset to where it was (R16G16 float). The sky (no depth) goes as a direction. Nothing else moves
  for it: soldiers, debris and particles are moved as the wall behind them would be, and the clipping below keeps them
  from trailing.
- **Resolve** (after SMAA's blend, into our copy of the frame): the history (RGBA16 float, two in turn) sampled there
  with Catmull-Rom, clipped toward the middle of the 3 x 3 colours around the pixel now (YCoCg, mean +- 1.25 sigma,
  within their min/max), blended 10% new (up to 25% when moving fast), each weighed down by its brightness. The
  weapon's pixels (depth after the clear) take the history from the same place (it moves with the view).
- **Fences at shallow angles** still flicker a little with the view still (wires thinner than a pixel are in some
  jitter offsets' samples and not others', and the clip drops them). Anisotropic filtering 16 helps. Tried and
  removed: loosening the clip and slowing the blend for pixels still for 24 frames steadied the fences but left
  much stronger trails behind soldiers moving while the view was still (user's choice: flicker over trails).
- The sharpen takes the frame's alpha from the SMAA result (the history's alpha is unused). No history
  (first frame, a frame without TAA before it, the view unknown) or a place off the frame: the new frame as it is.
- **Sharpen:** contrast-adaptive (after AMD's CAS: 4 neighbours, weight from the local min/max), strength from
  `taa_sharpen`, from the resolve into the frame. The history keeps the unsharpened result.
- **Not done:** no motion of moving objects (none from the game), no camera cut test (the clipping limits it).
