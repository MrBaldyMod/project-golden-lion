# Widescreen

The game draws a 640x480 4:3 frame only and never reads the console's widescreen flag (it only tests PAL60).
`widescreen` in `settings.toml` (default `true`), or **Widescreen** on PC Options > Display (16:9 / 4:3), chooses:

| Setting | In play (the 3D world drawn) | Menus, loading screens | Movies |
|---|---|---|---|
| on, output 3:2 or wider | 16:9: the view is wider, the height the same (Hor+); the HUD and text keep their shape in the middle 4:3 | the 4:3 picture stretched to the window's shape | 4:3 with bars at the sides |
| off, or a narrower output | 4:3 with bars at the sides | 4:3 with bars at the sides | 4:3 with bars at the sides |

`src/common/widescreen.{h,cpp}`; `widen = (16/9) / (4/3) = 4/3` while on.

## 3D view

The camera's view setter `0x42790` (thiscall, ecx = the camera; horizontal and vertical half-angles in radians)
stores their tangents at `+0x2C` / `+0x30` and marks the camera (`+0x140`). The projection build `0x42A20` passes
the two tangents to `0x53A80(tan h, tan v, near, far)`, which makes `D3DXMatrixPerspectiveLH(2 near tan h,
2 near tan v, near, far)` (`0xAFF6E`), and the view frustum (`CFrustum::Set` `0x42A80`) is built from the same
tangents. The two are used each on its own, so multiplying the horizontal tangent by `widen` is the whole of Hor+:
the vertical view, the projection's y scale and the culling all follow without another hook.

- `src/game/hooks.cpp` overrides `0x42790`: every call (the player cameras from `0x64171`, `0x44287`, `0x4436C`,
  and the level start's resets `0x4482E`, `0x4489B`) has its horizontal tangent widened, after the fov setting.
- The first-person weapon has a projection of its own (`0x649CC` area: `0x53A80` called from `0x64D68`, and from
  `0x64DBC` in split screen, with tan a and tan 0.75a). The `0x53A80` override widens the horizontal tangent of those
  two calls only (return addresses `0x64D6D`, `0x64DC1`).
- Other tangents (`0x35775`, `0x358E7`, `0x35B24`) are not the player's view and are left alone.
- The sky box test (`0x65E70`, see [input.md](input.md), "Field of view") also runs when widened: at 16:9 and the
  game's 70 the view's corners are about 47 degrees from its centre, past the game's 45.
- Near plane: a camera's near distance (`+0x24`, far `+0x28`) is read by the projection build `0x42A20` and the
  frustum `0x42A80` (thiscall on the frustum, camera as its argument). The near plane's sides reach out
  `near × tan(half-angle)`; widened (or a wider `fov`) they passed the player's distance from a wall beside him and
  the wall was cut away when turning next to it. Overrides of both scale the near distance by
  `min(1, tan 35° / tan h, tan 26.25° / tan v)` for the build only and put the game's value back, so the plane is
  never wider or taller than the original. Narrower views (aiming, scopes) and the weapon's own projection keep the
  game's. The host depth buffer is a reversed 32-bit float (D32S8), so precision is not a concern.
- The mouse is unchanged: the scope scaling and wheel zoom work on the game's angles, and the widening is one
  factor on top.

## Frame shape and the 2D

A renderer extension (`widescreen::Start`, from `GameInfo::init`) does the rest on the render thread. SDK hooks
added for it are in `sdk/LOCAL_CHANGES.md`: `Extension::ScreenX`, `PresentAspect`, `Edits`. Having an extension
makes the renderer D3D12 whatever `renderer` says (the SDK's rule).

- A frame is shown wide when, in play, it draws the 3D world on the frame's own target: a draw that is not
  pretransformed, with a depth test other than "always". In play is a player camera set in the last 0.5 s
  (`widescreen::CameraSet` from the `0x42790` override) or the game paused (`0x2FA370 + 0x6C`). The front end's
  own 3D, if any, uses cameras that are not widened, so it is not shown wide.
- In a wide frame, the pretransformed (XYZRHW) draws after the world without a depth test, which are the HUD,
  text and pause screen (FVF `0x144` in a capture), are drawn at `320 + (x - 320) / widen`: they keep their shape
  in the middle 4:3. In a draw with a straight side on the frame's left or right edge (two vertices there at
  different heights, read from its vertices) the vertices on the edge stay, so fades, flashes and the scope's black
  bars still reach the edges. Any other draw is squeezed whole: the compass is a rotating quad whose corner passes
  the left edge at some angles, and with the edge rule that corner stayed put and stretched it. A first fix squeezed
  every draw not spanning the whole width, which shrank the scope's side bars (both fixed 2026-12-07). A texture with an opaque black border (a full-screen mask) is drawn in texture mode: its middle keeps
  its shape and the border fills the sides.
- HUD position (`hud_edges`, default on; PC Options > Display): in a wide frame, not paused, a draw squeezed whole
  wholly left of the middle (the compass) is squeezed toward x 0 instead of 320, one wholly right of it (the ammo
  icon and counts) toward x 640. Each half of the 4:3 HUD then sits against its side of the frame with its own
  margins, keeping its shape. The HUD is drawn as separate small draws (crosshair, four compass pieces, the bullet
  icon, one per number string in a capture), so each piece moves as a whole. Draws across the middle (crosshair,
  centred messages, subtitles, full-screen overlays) stay centred. Paused, nothing moves (the pause text would
  split). Anything else in play drawn wholly on one side moves with the HUD. A draw starting in the left 10% and
  centred left of 45% of the width also goes with the left half: the typed mission place and time (x 40, above the
  compass) jumped back to the middle 4:3 once a line crossed the middle (2026-12-08, not yet confirmed).
- `PresentAspect` is asked by `BlitFrame` at each present: 16:9 for a wide frame, else 4:3. A present with no
  draws since the last keeps the shape. The log has `widescreen: frames shown at <aspect>` on each change.
- Menus and loading screens are stretched (the user's choice until the menus get art of their own: a full screen
  looks better than bars): a frame with no world, not in play (`InPlay`) and with no movie playing is shown at the
  output's shape with nothing squeezed, so `BlitFrame` stretches the 640x480 picture. Movies play synchronously
  inside the movie player `0xA7550`; its override in hooks.cpp marks the call (`movies::Started`/`Ended`/`Playing`),
  so the boot movies and a bonus or briefing movie started from the menus stay 4:3. Leaving play (quit from the
  pause screen) the frames stay 4:3 for up to 0.5 s, until `InPlay` lapses.
- `widescreen::Picture` is the game's 4:3 picture in the window as it is shown (the whole frame at 4:3 or stretched,
  the middle 4:3 of a wide one). The menu pointer (`menu_mouse.cpp` `FrameIn`) and the PC page (`pc_menu.cpp` `GameFrame`)
  use it.

## Not done / to check

- The render resolution is one scale for both axes (from the output's height), so a wide frame's horizontal
  resolution is stretched by `widen` (1440 pixels across 1920 at 1080p, 100%). A wider render target would fix it.
- To confirm in play: cutscenes (their camera is the main camera `0x2FBEA0`, set from player 1's), the pause screen
  (drawn over the live world), scopes and binoculars, split screen, switching the setting from the pause page, and
  any CPU-projected 2D in play (a sun flare, markers) that the squeeze would move.
