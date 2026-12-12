# Lighting

Our own lighting on top of the game's baked look, drawn by the renderer extension (`src/common/lighting.cpp`, called
from `widescreen.cpp`'s extension). D3D12 only, as every extension is. Plan and steps: `docs/PLAN.md`, M12.

## What the frame gives us

Frontline's lighting is baked into lightmaps and vertex colours. A frame has the finished colour and the depth
buffer, nothing else: no separate surface colour, normals or positions. So added light works well on top of the
colour, while real sun shadows over the whole world would darken places that are already dark.

- **Order of a frame in play:** a clear (colour, depth, stencil), the sky box (no depth test), the world, then a
  clear of the depth alone (flags `1`), the first-person weapon (vertex program `B0471C41`), then the HUD
  (pretransformed, depth test off). The world's depth is whole just before that depth clear. Cutscenes with no
  weapon reach the HUD with it instead. Our passes run at whichever comes first (`Extension::Clearing`,
  `Extension::Bound`), so the weapon and the HUD are drawn over them.
- **View x projection:** the world's vertex programs take the clip position as `c0..c3`, as rows (`clip.x =
  dot(c0, position)`). The static level has no world matrix of its own, so the most common `c0..c3` of a frame's
  world draws is its view x projection (60-97% of the world draws, D-Day and others). Taken from the draws, it belongs
  to the frame being drawn. The main camera `0x2FBEA0` holds the same at `+0x100` (row vectors; view `+0x80`,
  projection `+0xC0`, world `+0x40`, built by `0x42BE0`), but read from the render thread it can be a frame apart.
- **Depth:** a 32-bit float buffer stored reversed, `1 - z/w`, 0 where nothing was drawn (the sky). Every level seen
  uses a z buffer (`D3DRS_ZENABLE` 1), not a w buffer.
- **World axes:** z is up. A game unit is a metre.
- **Current level:** the game state object `0x2FA430` keeps the mission at `+4` and the level at `+8` (getters
  `0x79600`, `0x79610`). The level load `0x443A0` builds `data\<mission>\<mission>_<level>\` from them.

## Check views (dev build)

F4 cycles world grid, normals, distance, off. The grid's lines must stay on the surfaces as the camera moves.
Confirmed in play 2026-12-12.

## Atmosphere

`atmosphere` in settings.toml and PC Options > Display (default off). Per level in `resources\lighting.toml`: a
`[default]` table, and a `[level."<mission>_<level>"]` table that takes the place of any of its keys. The file is
written with the defaults if it is missing, and read again when it changes. The defaults have no rays or fog, so a
level shows them only once it has been tuned.

- **God rays:** a half-size pass into our own texture. Each pixel walks 48 steps toward the sun's place on screen,
  adding up what shines on the way: sky pixels (no depth) brighter than `rays_threshold`, plus a disc of `sun_glow`
  at the sun for skies that have no sun drawn. Each step weighs `rays_decay` of the last; a step that leaves the
  frame ends the walk. A sun far off the frame or behind the view is put 1.5 frames from the middle in its direction,
  so the rays keep coming from its side. They fade over the last 30 degrees before `rays_reach` (degrees between the
  view and the sun; 180 keeps them always).
- **Fog:** by distance from the eye past `fog_start`, density `fog` per 100 units, towards `fog_colour`; not on the
  sky.
- A full-size pass lays the fog on the frame, then adds the rays in the sun's colour times `rays`.

The dev build's editor (F2) changes the current level's values live. V puts the sun where you look, and Enter saves
the level's table.
