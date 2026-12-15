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

`atmosphere` in settings.toml and PC Options > Experimental (default off). Per level in `resources\lighting.toml`: a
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
- A full-size pass lights the frame by the game's lights (below), lays the fog on it, then adds the rays in the
  sun's colour times `rays`.

The dev build's editor (F2) changes the current level's values live. V puts the sun where you look, and Enter saves
the level's table.

God ray fixes: hairline cracks between a wall's polygons have no depth and counted as sky, so each threw a streak
over the wall; a pixel now shines only when the pixels 3 away across and down are sky too. And the rays are light in
the air between the eye and the surface: a surface takes 1 - exp(-distance / `rays_air`) of them (per level,
default 25 units; 8 still streaked as near walls slid past the sky gaps behind them while walking), so a wall close by
doesn't get rays from the sky beyond its edge streaked over it. The composite takes the half-size rays (and the fog's glow) only from texels at
the pixel's own depth (the 2 x 2 a filter would use; the nearest when none match): a plain filter gave near objects'
edges the sky's rays, fringes that crawled while walking (parallax). The sky test (5 depth loads with the crack check, and
the colour) is made once a half-size texel in a pass of its own (`sky`, bright colour + a sky flag) before the rays,
which read one texel a step: a view of mostly sky or open water (no depth) had cost 6 loads at each of 48 steps.

## The game's lights

The game makes short-lived lights for explosions (`0x970CE`, light `0x9BCE1511`, placed a little above the blast),
weapon fire (`0x98427`, attached to the gun), scripts (`0x22249`) and soldier effects (`0x31B9B`, `0x3206C`). They
are objects of 0xB0 bytes (constructor `0x435E0`, base vtable `0x12F898`, subclasses `0x12F9B8` and `0x12FAD8`) in
two pools of the light manager `0x19A1F8`, created by `0x43760` (by name, from a table) and `0x43770` (by template):

| Manager | Pool |
| --- | --- |
| `+0x30` | storage, `+0x34` live list head (`0x19A22C`), `+0x38` free list, `+0x40` count |
| `+0x44` | storage, `+0x48` live list head (`0x19A240`), `+0x4C` free list, `+0x54` count |
| `+0x2C` | the scene each light is added to (`0x74400`) and taken from (`0x74440`) |

| Light | |
| --- | --- |
| `+0x30` | matrix (64 bytes, rows); its owner sets it whole (vtable `+0xE0`); the place is the last row, `+0x60` |
| `+0x70` | colour RGBA floats: the template's colour bytes for the animation frame times its intensity (`0x43290`) |
| `+0x80` | 90.0 at construction |
| `+0x84` | radius: template `+0x2E` (short) / 16; vtable `+0x48` tests that sphere against the view |
| `+0x90` | template: `+0x70` play mode (0 once, then freed; 1 loop; 2 back and forth), `+0x72` frames, `+0x74` colours (4 bytes a frame), `+0x78` intensities (float a frame) |
| `+0x94` | animation frame (word), `+0x96` direction bit |
| `+0xA0` | next in its list |

`dynamic_lights` in settings.toml and PC Options > Experimental (default off). After each gameplay frame (`0xA8230`
override) the game thread copies the live lights (place, radius, colour / 255). The composite pass takes the 32
nearest the eye and adds, to each world pixel within a light's radius times `lights_range`: its colour x (1 -
distance / radius)^2 x the facing (the normal rebuilt from depth, `0.25 + 0.75 x cos`, soft as the normals are
rough), times `lights` and times the pixel's colour plus 0.08, so dark places still catch some. Not on the sky, and
the first-person weapon (drawn after the pass) is left as the game lights it. The dev build logs each kind of light
once (`lighting: game light`), to set the scale by.

Only grenades make a light of the game's own in play (template `81EEE184`: warm white 253 245 232 of 255, radius
8). The light at `0x98427` (`0xA2401755`) is a projectile's; muzzle flashes and other explosions have none. So we
add our own:
- **Muzzle flashes:** the hook at `0x991D6` in `FireBullet` (after the shot's sounds, esi the weapon; gunfire.cpp
  shares it) queues the weapon. The weapon update's `0x99596` is reached by the player's shots only; at the frame's
  end a short light (0.07 s, warm, radius 5; 2.5 for other soldiers) goes a little ahead of the shooter: for the player ahead of and below
  the camera (`0x2FBEA0 +0x40`: right, forward, up, place), for others chest high ahead of the holder (weapon
  `+0x300`; a soldier's matrix rows are at `+0x22B0`, `+0x22C0`, `+0x22D0` and its place at `+0x22E0`, its vtable
  `+0x38`..`+0x44`; the player's `+0x30` block is all zero). Grenade throws (weapon type `+0x2E4` 33 or 34) go
  through the same spot and get none.
- **Explosions:** particle systems live in two lists (manager `0x1B4C40 +0x54`, next `+0x120`; whole-record pool
  `0x1B4CA8`, next `+0x100`), each keeping its matrix at `+0x90` (place `+0xC0`) and record at `+0xF0` (id at
  `+0x48`). A system not in last frame's list is new; ids in our table get a light. The dev build logs new ids
  (`lighting: effect`) with their record's colours and sizes and distance from the eye, to fill the table.

Particle records seen together in play (one frame, one place), from the dev log:

| Blast | Records | Light on |
| --- | --- | --- |
| grenade (`0x96FE0`) | `1CD6E4B5` (additive flash), `4F2B8179`, `FB394D09`; `4822CD8F` in water | the game's own light |
| shell / mortar | `25577D51` (additive white flash), `D63D87E2`, `4F34D658`, `BC5E2CEB` | `25577D51` |
| larger (barrels, vehicles, scripted) | `2710573F` (additive white flash), `E53CDD2D`, `B58DBEDD`, `3E400F96`, `A7495E2C`, `E00B3A16`, `22E95DB3`, `44B676DB`, `DDBF2761` | `2710573F` |

The record's render type `+0x79` is 0 for additive (flashes, sparks), 2 for blended (smoke, dust). Its colours are
RGB bytes at `+0x71`, `+0x75`, `+0x7A`. Fires are systems that run until removed (life `+0x88` = 0) with a warm
yellow first colour (`58CA9194`: FF FF 74 to 76 00 00; `24B0B10E`; fires placed by the level have id 0: campfires
sizes up to 0.9, a burning haybale up to 3.7). Any such system is lit while it lives, flickering, its reach
(4 + 3 x size), strength (1 + size / 2) and height (0.3 + 0.4 x size) set by the largest of its sizes `+0xCC`..`+0xD8`;
at most 64 a frame (the 64 lights nearest the eye are drawn, after lights closer than 0.5 m to each other are merged into one: colours summed, the colour-weighted middle, the largest radius; the windmill's bursts had filled a 32 limit and flickered as the cut changed).

A burning windmill's sails make `AC887211` (additive, 0.08 s, its particles 0.8 s) about 50 times a second along the
sails as they turn. Each gets a short weak light (0.8 s), so together they glow along the sails.

The light is laid on the pixel's colour half from its neighbourhood (four pixels two away), so dark seams in a texture
don't stand out more as the light gets stronger; a pixel whose normal can't be rebuilt (neighbours with no depth)
takes one facing the eye, and anything not finite is dropped.

The levels have hairline cracks between polygons (1-2 pixels with no depth, or far geometry behind them). Unlit,
they showed as black lines next to a strongly lit wall. A pixel farther than both its neighbours on an axis (across,
down or a diagonal; both sides within 10% of each other and at least 2% nearer than it) takes their mean depth (a
plane's stored depth is linear across the screen), the neighbour's normal and the neighbourhood's colour. Fog uses
the filled depth too. The F4 normals view shows filled pixels in magenta. A pixel with nothing nearer 2 pixels away across and down
(open sky) skips the search.

Depth precision: the inverse view x projection takes the clip z/w, which is 1 - d for the stored d. Computing 1 - d
in the shader and then the inverse's rows (whose near-plane terms are large and nearly cancel) lost most of d's
precision: positions came back in steps a few pixels wide, the rebuilt normals striped (every ~7 pixels on a wall at
a distance) and strong lights drew them as dark vertical lines. The shaders now get the inverse with that 1 - d
folded in on the CPU in doubles (`Invert`'s rows), so they take d as stored.

## Lamps

The levels have no lights of their own: lamps, lanterns and windows are baked into the lightmaps and vertex colours
(the only lights the game makes are short ones for blasts, shots and a script command, see above). So lamps are ours:
per level, `lamps` in `resources\lighting.toml`, each `{ place = [x, y, z], colour = "RRGGBB", radius, strength,
flicker }` (flicker 0 steady, 1 a flame's). They join the dynamic lights each gameplay frame (the 64 nearest, merged
within 0.5 m, scaled by the level's `lights`), so they are drawn only with `dynamic_lights` on.

In the dev editor (F2): L puts a lamp where the crosshair meets the world, 25 cm off the surface toward the eye (the
world line test the blood uses, shoot-through surfaces passed; 3 units ahead when nothing is within 100), with the
chosen lamp's colour and size; K chooses the lamp nearest the crosshair, Tab the next, Delete removes it; its place,
colour, radius, strength and flicker follow the level's rows. The chosen lamp pulses while the editor is open.

The baked light under a lamp is lit again, so keep them soft; their gain is on what moves through them (soldiers).
Like the other lights they shine through walls within their radius.

## Volumetric fog

`volumetric_fog` in settings.toml and PC Options > Experimental (default off); per level in lighting.toml and the F2
editor: `vfog` (density a unit at the base, 0 none), `vfog_height` (the base's world z; H in the editor puts it at
your feet), `vfog_falloff` (how fast it thins above the base; below it thickens, up to 8 times), `vfog_colour`,
`vfog_glow`, `vfog_forward`. Separate from the atmosphere's distance fog, which stays as it was.

- What it hides: in the composite, full size (so edges stay sharp), the fog between the eye and each pixel in closed
  form for an exponential with height; the pixel goes toward `vfog_colour` by that much. The sky counts 150 units of
  fog, so the horizon fades into it and looking up clears it. Drawn after the lights and the distance fog.
- The glow: in the half-size pass (rgb, with the god rays; occlusion stays in alpha), for each dynamic light or lamp
  whose radius the view line crosses, 6 steps over that stretch: the light's falloff as on the surfaces, the fog's
  density there, what of it reaches the eye, and more when looking toward the light (Henyey-Greenstein,
  `vfog_forward`; 1 all round at 0). Scaled by `vfog_glow` and the level's `lights`; needs dynamic lights on. The
  rays pass now colours its own output (the rays' colour moved there from the composite).
- Water: the water's surface writes no depth, so the view line ran on to the bottom through the fog, which lit the
  water up and hid it. `vfog_water` (the water's world z; W in the editor sets it where you aim; -100000, no water,
  by default) ends the fog and the glow where the line goes under it, and with the eye under the water there is
  none. One flat height a level.
- Not blocked: the glow around a light isn't stopped by walls (no shadows in the air); keep radii modest.
- Cost: each pixel loops over the frame's lights. Lights whose radius reaches none of the view (the four side planes
  of the view x projection, which also leave out what is behind the eye) are dropped on the CPU before the 64 are
  picked; the dev overlay and editor show how many. Many lamps in view at once still cost: one lamp for a cluster.

## Contact shadows

`contact_shadows` in settings.toml and PC Options > Experimental > Shadows, under Dynamic lights (default off); per level
`shadows` (strength, 0 to 1) and `shadows_length` (units) in lighting.toml and the F2 editor. In the composite, each
light that would show on a pixel (dynamic lights and lamps) is checked along the line from the pixel toward it, up to
`shadows_length` and short of the light: 16 steps, closer together near the pixel, starting from a 4 x 4 ordered
pattern; the line starts lifted off the pixel's surface along its normal (1 cm plus 0.4% of the distance). Each step
is put on the screen with the view x projection; when the frame's surface there is nearer the eye than the step by
more than a bias (2 cm + 1%) and less than a thickness (0.5 units + 2%), something stands in the way and the light
there is cut by `shadows`. The cost is 16 steps a light, so only the two strongest lights on a pixel get their own
check; the rest share one toward their middle, weighted by how much each adds (a cluster of lamps is close to one light
there): at most 3 checks a pixel, which a room of lamps had made the costliest part of the lighting. That was still the costliest part, so the checks run in a pass of their own at half size
(a quarter of the pixels): each texel keeps how much of its light gets through, weighed by the lights' brightness
(`R16_FLOAT`, the pass's fourth texture, t3), and the composite multiplies the pixel's light by it, averaged over the
4 x 4 texels around it at the pixel's own depth like the occlusion (which also evens out the steps' 4 x 4 start
pattern). A step only just in the way (near the bias or the thickness) counts partly: with all or
nothing, the steps' different starts showed as dotted shadow edges. Only what is on screen can cast: a step off the frame ends the look, and the first-person
weapon is drawn after the pass, so it casts none.

## Ambient occlusion

`ssao` in settings.toml (default off; PC Options > Experimental > Ambient occlusion); per level `ao` (strength) and
`ao_radius` (units) in lighting.toml and the F2 editor. It shares the rays' half-size pass (the pass takes three
textures and the composite already reads depth, frame and rays): rays in rgb, occlusion in alpha. Each half-size
pixel takes 12 points of the world on a spiral within `ao_radius` of it on screen (at most 8% of the frame's height
across); a point above the surface (along the rebuilt normal) shades it, more when nearer and more overhead
(scalable ambient obscurance). The spiral's turn and spacing come from a 4 x 4 ordered pattern over the half-size
pixels, and the composite averages exactly 4 x 4 half-size texels around each pixel, so every result sees all 16
turns once and the pattern cancels (a hash per pixel with a 3 x 3 blur left a fine grain that swam as the view
moved). Each texel counts only where its depth is within 3% of the pixel's, so there are no dark halos past an
object's edge. The occlusion
darkens the frame's colour (the baked light) before the dynamic lights add theirs; the first-person weapon is drawn
after the pass and is not shaded.

Up close the radius would cover much of the frame; it is held to 8% of the frame's height on screen and the radius
in the world shrinks in step. Holding only the screen radius left the full world radius inside a few pixels: near
the eye (a door jamb walked past, the floor when crouched) everything shaded at full weight, dark patches that
moved with the view. The dev build's F4 "occlusion" view shows the blurred occlusion alone (white open, black shut).

Far off, the radius covers only a few pixels on screen and the samples shade patchily, which shows where the
distance fog starts. The composite fades the occlusion by distance from the eye: full up to half of `ao_distance`
(per level, default 100 units, 0 no limit), none at `ao_distance`. The F4 view shows it faded.

Normals near the eye: a normal is the cross product of the steps to the neighbouring pixels, and one too short to
use faces the eye instead. That test was a fixed floor (squared length 1e-12); at 2560x1440 neighbours within about
1.5 m of the eye are under a millimetre apart, so every normal there failed it. Facing the eye, a floor up close
shaded itself by about 30%, cut off sharply at that distance (the "square" under a crouched player, door jambs).
The test is now relative to the steps' own lengths (the sine of their angle above 0.001). This also fixed the
dynamic lights' facing up close.
