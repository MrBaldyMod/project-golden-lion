# Input

## Keyboard and mouse today

`src/common/kbm.{h,cpp}` makes the keyboard and mouse a virtual controller on port 1, through the runtime's
`GameInfo` hooks (`window`, `message`, `pad`); no SDK change. Port 1 always reports a controller, so the game runs
without one; a real controller on that port still works.

- Keys are read while the game window has focus. Each action's keys are in `[controls]` of `settings.toml` beside
  the exe (see below), and each action presses one button of the game's default "MOH Sharpshooter" layout. A mouse
  wheel notch holds its button for 0.06 s.
- The mouse turns the player directly in play. Hooks in `config/game.toml` call `src/common/mouse_look.cpp`:
  - on foot at `0x6351A`, mounted gun at `0x62A4B`
  - each adds 0.05° × `[mouse] sensitivity` per count to the player's yaw and pitch. On foot it is scaled the way the game scales the look
    rates: only in the zoom state (`+0x4E4 & 0x10`, path `0x6243C`). Walking (path `0x630F0`) is unscaled.
  - `[mouse] zoom_sensitivity` eases that zoom scale: the mouse gets `scale ^ (1 - zoom_sensitivity)`. 0 is the
    game's own, 1 no slowdown, the default 0.5 its square root. The game's slowdown was too strong for a mouse. The
    older name `zoom_slowdown` (the other way round, 1 the game's own) is still read when the new key is missing.
  - Scopes (Springfield, Gewehr; `+0x4E6 & 2`): `+0x538` is the view's horizontal half-angle in degrees (camera
    `0x42790` takes its tangent; 35 unzoomed, `0x136484`). The scope's target `+0x53C` starts at 35 and the d-pad
    zoom moves it between 5 and 35 (`0x61EAF`). The game's scale `(fov − 5) × 0.0333 × 0.26 + 0.04` is close to
    `0.3 × tan(fov) / tan(35°)`. Easing all of it made full zoom (5°) about three times too fast on screen, so the
    mouse gets `ease(0.3) × tan(fov) / tan(35°)`: the eased value at the widest view, times the zoom's own ratio, the
    same on-screen speed at every zoom level.
  - Scope zoom: `zoom_in` / `zoom_out` in `[controls]` (WheelUp / WheelDown by default) step the scope's target
    `+0x53C`, each wheel notch or key press multiplying the magnification (tan of the half-angle) by √2, within the
    d-pad zoom's limits (5 and 35, `0x12D968`, `0x136724`): six steps from widest to full zoom. The on-foot hook
    takes the steps each frame (`kbm::TakeZoomSteps`) and drops them unless the player looks through a scope
    (`+0x4E6 & 2`). The d-pad zoom still works.
  - No weapon change through a scope: `src/game/hooks.cpp` drops the player script's next / previous weapon events
    (18 / 19, from actions `0x13` / `0x14` at `0x63B2B`) while `+0x4E6 & 2`, from the keys and a controller alike, so
    the wheel only zooms there.
  - it follows the game's invert-look option (per port in multiplayer, `0x2FB893 + port × 0x1C`), and the game's
    clamps and wraps still apply
  - only the player on port 1, found in the game's player list, is moved
- In the front end and on the pause screen the mouse is a pointer (`src/common/menu_mouse.cpp`, `docs/menu_mouse.md`):
  hover highlights, left click selects, right click goes back, the wheel browses. While it is up, the mouse bindings
  in `[controls]` are ignored.
- Elsewhere, the mouse moves the right stick instead. The hooks own the mouse while they run, and lose
  it after 0.25 s without a call; counts gathered meanwhile are dropped.
- The mouse is read from raw input while the cursor is captured. It is captured on focus or a click in the window,
  and released on Alt+Tab.

## Firing

The fire action (`0xE`) sends the player's script event 16 each frame it is held (`0x63954`, not while `+0x1230`
counts down), and event 148 each frame it is not, with a shot of type 1 to the weapon (`0x64F20`, the weapon stops).
The script is level data: class `player` in each `level.viv` (one copy for every level; `player_6_1` and
`multiplayer` derive from it and leave its firing alone). Its machine 0, as read with the GameCube decomp's script
disassembler:

- state 0 (ready), event 16: sets var 0 (trigger held) and enters state 8 (16 for grenades)
- state 8 (firing), entry: when var 1 (weapon ready) is set, clears it and plays fire animation 8004 on the weapon
  (8011 for the last round of a Garand or Springfield). The animation's event 125 calls `PlayerFireMyWeapon`: a
  shot of type 0, which the weapon fires when its timer `+0x2D4` is out, then adds its fire delay.
- state 8, event 21 (the weapon's timer ran out, `0x99519`): sets var 1; if the trigger is still held, enters
  state 8 again (the animation restarts, the next shot), or state 9 on an empty clip
- state 8, event 26 (the fire animation ended): back to ready (state 6) once var 1 is set, or reload
- state 8, event 148: clears var 0; event 16 only sets it

So a held trigger fires at the weapon's rate, but a new pull after a release waits for the old fire animation's end.
For the automatic weapons (types 20 Thompson, 21 MP40, 24 StG 44, 25 BAR) `src/game/hooks.cpp` overrides the
script event call (`0x2E850`): on event 16 after a 148, when the script is in state 8 (thread 0 `+0x1C`, script
object at player `+0x3E0`), not on a mounted gun, the clip is not empty, the weapon is not reloading and its timer
is out, it sends event 21, the event a held trigger gets. State 8 is entered afresh and the fire animation starts
again from its first frame. The weapon's timer still sets the rate of fire; when it is not yet out, the weapon sends
event 21 itself when it is. Weapon (`player weapon +0x34F4`): `+0x2A0` properties, `+0x2D0` reserve, `+0x2D2` clip,
`+0x2D4` timer, `+0x2D8` shot type, `+0x2E4` type, `+0x2EC & 1` reloading.

## Weapon keys

`weapon_primary`, `weapon_pistol`, `weapon_special` and `weapon_grenade` in `[controls]` (1, 2, 3, and 4 or G)
select a weapon of their category. From a weapon of the category, the key takes the next one of it that the player
has (a second rifle, the other grenade kind); otherwise the one of it last held, else the first in the list. A
category with nothing usable does nothing.

The player's 45 weapon slots (player `+0x56C`, `+0x568` the current one, -1 for none) are indexed by weapon type:
`CycleWeapon` (`0x5C850`, thiscall `(direction, only slot or -1)`, `ret 8`) walks them, and the script's
`GetPlayerAmmo` takes a type as the slot. A slot is selectable by the weapon object's `+0x3556 & 4`, grenades by
rounds left (clip `+0x2D2` plus reserve `+0x2D0`; `0x64EE0`). The types, named by their pickup prompts (the weapon
CRC switch in `GetWeaponInfoByCRC` gives each its prompt string, 348 on, in the text of `DATA/chars.bum`):

| Category | Slots |
|---|---|
| primary | 14 M1 Garand, 15 Springfield '03, 16 Gewehr 43, 20 Thompson, 21 MP40, 24 StG 44, 25 BAR, 29 shotgun |
| pistol | 6 Colt .45, 7 Walther P38, 8 silenced pistol |
| special | 30 bazooka, 32 Panzerschreck |
| grenade | 33, 34 |

Slot 37 has no prompt; a level message (453) forces the player to it through script state 6. It is in no category.

The switch goes through the script as the wheel's does, with its checks and its put-away and draw animations. Script
state 0, event 18 (next weapon), when the player can switch (`PlayerCanSwitchWeapon`): var 9 = 1, var 12 = -1,
state 11 (put away, `DisablePlayerShoot`), then 12 (put-away animation 8001), then 13, whose entry calls
`PlayerSwitchWeapons(var 9)` (built-in `0x20290`, `CycleWeapon(var 9, -1)`) or, when var 12 is not -1,
`PlayerForceToWeapon(var 12)` (`0x253A0`, `CycleWeapon(1, var 12)`), and plays the draw animation 8000. Script
globals are the int array at thread `+8`.

`src/game/hooks.cpp` reads the key each frame after the player controller (`0x61B70` override), picks the slot, and sends event 18 as the game does (`immediate` 0). Its `0x5C850` override then turns
the next `CycleWeapon(dir, -1)` for that player into `CycleWeapon(dir, slot)`. When the script does not start the
switch (states 11 to 13 within two frames), the request is dropped. No key works on a mounted gun or through a
scope. (The keys first ran in the trigger events 16/148: the controller sends release only while the last trigger value
`+0x740` is not 0, which only a pull sets (`0x63968`, `0x63AB0`), so the keys did nothing until the first shot of a
level.)

## Field of view

`src/common/fov.{h,cpp}`, setting `fov` (horizontal degrees, 60 to 120, default 70 = the game's own; PC Options > General,
Display). The game keeps each player's view as a horizontal half-angle in degrees at `+0x538`: 35 at the hip
(`0x136484`), moved each frame toward `+0x540` (`0x61DF8`, rate `+0x544`), which is the iron-sight view or the scope's
target `+0x53C` (5 to 35). `+0x538` is also read by game logic (`0x5D8D0`, the weapon code at `0x649CC`, the zoom
states), so it is left alone; only the camera gets the setting.

- Camera view setter `0x42790` (thiscall, ecx = camera; horizontal and vertical half-angles in radians, stores their
  tangents at `+0x2C` / `+0x30`). The game passes `h = +0x538 × π/180` and `v = h × 0.75` (× 0.5 more in split
  screen, `0x12D750`). Callers: `0x64171` (player update, camera `player + 0x7C0`), `0x44287` (camera loop, each
  player's `+0x7C0`), `0x4436C` (main camera `0x2FBEA0` from player 1's `+0x538`), and `0x4482E` / `0x4489B` (reset
  to 35 at level start).
- `src/game/hooks.cpp` overrides it and remaps only the calls returning to `0x64176`, `0x4428C` and `0x44371`. The
  view is a straight line in tangents through (tan 5°, tan 5°) and (tan 35°, tan(fov / 2)), identity below 5°: the
  hip view takes the setting, a full-zoom scope is unchanged, iron sights keep about the same zoom ratio from the
  hip. The vertical keeps the game's own tangent ratio to the horizontal. It is read each frame, so a change shows
  at once.
- `fixed_fov` (default on; PC Options, General, "Fixed FOV in scenes") gives those calls the game's own 70 in
  cutscenes and on mounted guns, easing to and from the setting (time constant 0.1 s, `fov::Shown`; a jump after a
  gap of 0.25 s, a load). A cutscene is the player having no control of the view: the player update reads the look
  actions only while `+0x4E6` bit `0x80` is set (`0x630C7`, `0x6243E`; GC decomp `m_flag396_01`). Script built-in
  AttachPlayerToProp (`0x23D10`, CRC `0xD1716AAB`) clears it when the weapon is hidden (the D-Day boat ride), the
  detach (`0x5957F`) sets it again. The death sequence (`0x60A50`) clears it too but also sets `+0x4E7` bit 2
  (dead), so the death view keeps the setting. The letterbox counts as well (`DisplayLetterbox` `0x211A0`, CRC
  `0x1635ADBC`, player 1's byte `+0x11E8`; Frontline seems not to use it). A mounted gun is `+0x4E6` bit 1.
  `fixed_fov_guns_only` (indented "Mounted guns only") leaves cutscenes at the setting; it does nothing with
  `fixed_fov` off. Widescreen still widens the view, and model detail and the near plane follow the view shown.
  Dev build: `fixed fov:` log lines on each change of state.
- `mouse_look.cpp` uses the shown view: the scope's mouse scale is `ease(0.3) × view(fov) / view(35)` and a wheel step
  multiplies the shown magnification by √2 (more steps from the widest view with a wider fov).
- The weapon model has its own view angle (`0x649CC`: `+0x538` × the weapon's `+0x3504`), untouched, so the gun does
  not change with the setting.
- Culling follows the setting: the scene's draw builds the camera's frustum each frame from its tangents
  (`CFrustum::Set` `0x42A80`, from `0x72B10`, planes at camera `+0x150`), and the level geometry (the compartments'
  portal trees) and objects (`IsPointVisible` `0x427C0`, bounding volumes) test against those planes. Both cameras are
  set every frame (`0x441B0` from the frame loop at `0xA8463`). Nothing found culls by a fixed angle. Compartments are
  only switched off by the level streamer reusing a buffer (`ServiceDataStreamer`, GC decomp names).
- Model detail follows the game's view, not the shown one. The soldier model draw `0x37890` (thiscall, vtable
  method; first argument a draw context whose `+0xC4` is the view and `+0xC8` the camera's projection at camera
  `+0xC0`) projects two points 0.1 either side of the model's position in view space and compares the squared screen
  width with `[0x143DEC]` (0.0004, read only there): over it the full head is drawn (face morphs: `0x9F870` sets up,
  `0x9EAB0` draws, vtable `0x139764`, morph weights to `c[167]`), else the plain one (byte `0x2F5444`). The plain
  head is modelled a little lower in the collar (the helmet stays at the head bone), so at fov 90 it showed nearer
  than on a console (D-Day part 2, the sitting soldier by the first ladder). hooks.cpp keeps each camera's own
  horizontal tangent from the `0x42790` override and the `0x37890` override scales the threshold by
  (game's / shown)² for that draw, so the switch distance is the console's at any fov and with widescreen.
- The sky box (`CSkyBox::Draw` `0x65E70`) draws a face only when `dot(forward, normal) > 0` (normals `0x147970`,
  forward from `CCamera::GetForward`, vtable `0x12F628` `+0x40`, camera `+0x50`). That is enough while the view's
  corners are within 45° of its centre (about 41° at 70); at 100 the clear colour (`FF303030`) showed through as grey
  "walls" that came and went with the mouse. hooks.cpp overrides it: while it runs each normal is `n + sin(a) ×
  forward` (a = the angle to the view's corner, from the camera's tangents), so the test becomes `dot > -sin(a)`.
  Off at the default fov.

## Settings file

`src/common/settings.default.toml` holds every default. CMake embeds it in the exe (`settings_default.h`,
`kDefaultSettings`) and copies it beside the exe after a build if no `settings.toml` is there yet
(`tools/copy_if_missing.cmake`). At launch the game applies the embedded defaults, then the file's own
`[controls]` and `[mouse]` (`kbm::Load`), and writes the default file if none exists (`kbm::Init`, which covers a
release zip, which ships without one). Unknown keys or action names are logged and skipped. The SDK's own
`app::Save` (only on a renderer fallback today) rewrites the file through `kbm::Save` and loses the comments.

## Default controls ("MOH Sharpshooter")

The in-game controls screen, and the player code that reads each action (player controller `0x61000`–`0x64000`,
action values from `0x4B8F0`):

| Controller | Action | Code | Default keys |
|---|---|---|---|
| Left stick | move / strafe | actions `7`, `8` | W A S D |
| Right stick | look / turn | actions `9`, `0xA` | mouse (look hooks) |
| RT | fire | `0xE`, analog (`0x6381B`) | Mouse1 |
| LT | aim | `0x10`, sets the zoom state `+0x4E4 & 0x10` when the weapon can zoom (`0x62078`) | Mouse2 |
| Y | jump | `0xB`: event `0x114` when on the ground (`+0x4E4 & 2`) and not zoomed (`0x61D30`) | Space |
| B | crouch | `0xC`: crouch or stand (`0x60BC0` / `0x5DA20`, `0x621CC`) | C, LeftCtrl |
| X | reload | event `0x11` to the player's script (`0x63B64`) | R |
| A | action (use) | `0xD`, `0x63BE5`; in multiplayer it posts event `0x12` instead | E |
| Black / White | next / previous weapon | events 18 / 19 to the player's script; none through a scope | WheelDown / WheelUp |
| RS click | melee attack | event to the player's script | F |
| LS click | center view | `0x16`: pitch set to 0 (`0x61CF5`) | Mouse3 |
| D-pad | sniper zoom, toggle HUD; browses menus | | arrows |
| (none) | scope zoom in / out | `+0x53C` (mouse_look.cpp) | WheelUp / WheelDown |
| (none) | walk (hold): the movement keys at `[movement] walk_speed` | see "Movement" | LeftShift |
| (none) | primary weapon, pistol, special weapon, grenade | see "Weapon keys" | 1, 2, 3, 4 and G |
| Back | call HQ for hints | `0x17` (`0x896C5`) | Tab |
| Start | pause | | Escape |

In menus A selects (also Enter) and B goes back (also Backspace). In the front end Escape is B too, not Start
(see "Esc" below).

The binding table built into the XBE (`0x145030`, layouts 0–3) gives action `0xC` to White and `0xF`, `0x13`,
`0x14`, `0x15` to X, B, Black, RS. That does not match the screen (B crouches, White is previous weapon), so the
chosen controller layout must be applied at run time; that path is not traced. Events `0x11`–`0x14` go through the
script VM (`0x2E850`), whose handlers are in level data. The keys therefore follow the screen, not the table.

## How the game reads the controller

**Controller read** (`0xB6600`, called each update from `0x4B7C0`):
- `XGetDeviceChanges` on `XPP_GamepadType`, then `XInputOpen` / `XInputClose` per port.
- `XInputGetState` (the game's only call, `0xB6694`) for each open port.
- One record per port, 0x90 bytes, at `0x303400` (4 ports, to `0x303640`).

Each stick axis becomes a float, `(v + 0.5) × (1 / 32767.5)` (constants `0x12D750`, `0x13BE20`), stored at:

| Record offset | Axis |
|---|---|
| `+0x00` | left X |
| `+0x04` | left Y |
| `+0x08` | right X |
| `+0x0C` | right Y |

An axis with `|f| < 0.25` (double at `0x13BE18`) is stored as 0, each axis on its own.

The rest of the record holds the digital buttons (`+0x10` held, `+0x1A` newly pressed) and the 8 analog buttons
(`+0x12` raw, `+0x1C` pressed past 1).

**Input manager** (global object at `0x1B5B58`; initialised at `0x4B770`, controllers read at `0x4B7C0`): 4 entries
of `0x938` bytes, one per port. Each entry starts with a pointer to its port's controller record.

**Controller bytes** (`0x4AF20`, per entry). The record becomes 34 bytes, which `0x4B7F0(port)` returns (null when no
controller is on the port):

| Index | Source |
|---|---|
| `0x00`–`0x07` | dpad up, down, left, right, Start, Back, LS, RS: 0 or `0xFF` |
| `0x08`–`0x0B` | LX, LY, RX, RY: `(f + 1) × 127.5`, truncated; Y is flipped (`(1 − f) × 127.5`), so up is low |
| `0x0C`–`0x13` | A B X Y black white LT RT, the analog values |
| `0x14`–`0x1D` | button pairs as axes, `(a − b) / 2 + 0x80` (index tables at `0x144648`, `0x144654`) |

**Actions** (`0x4B9B0`, each frame). 187 actions of 12 bytes per entry, at entry `+0x70`, initialised from the
definitions at `0x144660`: `+0` flags (word), `+2` dead zone (byte), `+8` value. A binding layout maps action to
source index: 4-byte pairs from `+4`, ending at action `0xFFFF`. The layouts are at `0x145030`, `0x104` bytes each,
and `0x4B8C0` selects one. `0x4B8F0(port, action)` returns an action's value.

Value flags:
- `1` analog
- `2` pressed this frame
- `4` signed (source − `0x80`)
- `8` squared response
- `0x10` two sources

An analog value has the dead zone taken off and the rest stretched back to full range.

| Action | Layout 0 source | Flags | Dead zone | Use |
|---|---|---|---|---|
| `7` | LY | signed | 32 | move forward/back |
| `8` | LX | signed | 32 | strafe |
| `9` | RX | signed, squared | 32 | turn |
| `0xA` | RY | signed, squared | 32 | look up/down |
| `0x11`, `0x12` | RY, RX | signed | 32 | (not yet traced) |

A stick therefore passes through three filters: the 0.25 float dead zone, the action's dead zone of 32 out of 128, and
for look a squared curve. That is why the mouse-as-stick feels wrong.

**Players.** `0x72580(i)` on `0x2FC188` returns player `i`; `0x147C94` holds the count. A player's port is at `+0x750`.

**On-foot look** (player controller, `0x62000`–`0x63800`, `ebx` = player):
- Rates per frame: pitch = action `0xA` × 0.03 / 128 × invert, where invert = `+1` unless the byte at `0x1B8056` is
  set. Yaw = −action `9` × 0.03 / 128, × 1.15 on one path (`0x630F0`).
- Path `0x624CD` also scales both rates for zoom:
  - zoomed (`+0x4E6 & 2`): `(+0x538 − 5) × 0.0333 × 0.26 + 0.04`
  - otherwise the weapon's factor `+0x350C` when the weapon's `+0x3530` is 2
  - doubled when `+0x4E8 & 2`
- `0x5CFA0(&pitchRate, &yawRate, dt)` adds recoil and shake.
- Then at `0x6351A`:
  - **pitch `+0x3EC`** += pitchRate × dt, clamped to ±1.45 rad (`0x136444`, `0x136448`)
  - **yaw `+0x3E8`** += yawRate × dt, wrapped by 2π (`0x136700`)
  - Down is positive pitch; turning right lowers yaw. `dt` is `[ebp+8]`.
- Skipped when `+0x4E6 & 1`.

**Mounted gun look** (`0x62930`–`0x62B4C`):
- The same actions, scaled by the gun's turn speed `+0x6F4`.
- `0x5CFA0` is called at `0x62A46`.
- Then **yaw `+0x528`** (limited to ±`+0x520` when that is set, wrapped by 2π) and **pitch `+0x52C`** (limited to
  ±`+0x524`).
- Sounds `0x16`/`0x17` start and stop with the turning.

## Movement

**On foot** (player controller, `0x62E14`–`0x63060`, `ebx` = player). Per frame:
- strafe = action `8` / 128, forward = −action `7` / 128 (`0x13644C`)
- On the ground the move is set directly, with no limit on its length (`0x62F03`):
  - `+0x90` = strafe × `0x1B8DB8`. That global is set to 0.0918 at startup (`0xDB480`).
  - `+0x94` = forward × 0.0918 (`0x136454`) going forward, × 0.0667 (`0x136458`) going back. Backwards is 27% slower
    by design.
  - "On the ground" is the flag at `[esp+0x1C]`, from a ray cast down at the top of the controller (`0x61C95`,
    `+0x4E4 & 2`).
- In the air the actions accelerate the move instead: `+= input × 0.0918 × 0.1`, then the length is held to 0.0918
  (`0x62F58`). Above 60 FPS the step is scaled by the frame's ticks (docs/frame_rate.md).
- Ladders and similar read action `7` alone (`0x62255`–`0x6239B`, calls `0x5DBE0` / `0x5DC30`).

A stick goes through the chain above. A full stick gives 128 left and forward but only 126 right and back (the byte
reaches 0 but only 255, and back needs −32768). At 45° a real stick gives each axis about 0.707 before the dead
zones, so roughly 0.6 after them: a little slower than straight.

**Keyboard** (`KeyboardPad` in `src/common/kbm.cpp`). Each axis asks for a part of its full action value:
- 1 for one key, 1/√2 on each axis for two (a diagonal);
- times `[movement] walk_speed` (10–90%, default 50) while the walk key (LeftShift) is held.

The move speed follows the action values linearly, so that holds in every direction. `ActionOf` emulates the chain
above for one axis. `StickFor` scans it once into the stick range of each action value, then takes the reachable
value nearest the part (a byte step is 1.33 action values) and the middle of its range.
- Diagonals: 90 on the 128 sides and 89 on the 126 sides (sticks ±25442 / ±25700), within about 1% of a full stick.
- Back diagonals come out between back and forward (0.0795), as a stick at 45° does.
- Walking at 50%: 64 / 62, and 45 on each axis on a diagonal. The smallest action value is 1, so 10% still moves.

### Floor gaps

Reported 2026-12-11: the archway near the end of Seaside Stowaway stops the player as if a pole stood in its middle,
more often the higher the frame rate (30 FPS mostly fine). Found in the code; the fix below confirmed in play
(2026-12-11: never stuck, slow, backwards, sideways, at several frame rates):

- The player's `CommitUpdate` (`0x63DA0`, vtable `0x1365C0` `+0x24`; names from the decomp's `player.cpp`) guards
  against leaving the level. A line from 0.4 m (`0x1364A8`) above the feet straight down to z −1e30 is tested against
  the world (`DisablePassThru` on). With no hit (result 1, `0x64014`) the velocity `+0x80` and local velocity `+0x90`
  are zeroed, `+0x4E4 |= 2` (on the floor), and `AttemptUpdate(0)` (`+0x1C`) puts the matrix (`+0x210`, position row
  `+0x240`) back at the frame's start position (`+0xB0`).
- A hairline gap between floor triangles makes the line miss when the player's centre lands over it. The next frame
  takes the same step from the same place, lands in it again and is stopped again, until the direction changes. The
  smaller the step (the higher the frame rate), the likelier a step ends in the gap.
- Other player physics, for reference: capsule (local `+0x340`, world `+0x390`), contacts collected by `OnCollision`
  (`0x64380`) in a vector at `+0x3F4` (count `+0x3FC`, 32-byte entries: normal, depth `+0x10`, object `+0x14`) and
  used by `ConstrainVelocity` (`0x5FC20`, three opposing contacts stop the player), `AttemptUpdate` `0x5F330` (delta
  kept at `+0x744`).

Fix (`src/common/floor_check.cpp`, `[[hook]]` at `0x64014`): on a miss, lines 4 cm and then 12 cm around the centre
(8 directions each) are tried; if one meets the world, the result is made a hit and the move stands. With none (a
real hole), the game's guard stops the player as before. `MOHF_FLOOR_CHECK=0` turns it off; the dev build logs each
miss (`floor check:` lines, the first 200).

## Peeking

While aiming, the move stick's forward axis (action 7, keys W/S) peeks: crouched, forward raises the eye toward
standing height; standing (when the player can crouch, `+0x4E7` bit 4), back lowers it toward crouching. Aiming
sideways is a slow sidestep (`0x5DA60`), not a lean.

The player controller (`0x61B70`) sets the eye height's speed `+0x3F0` each frame, unless a crouch or stand is under
way (`+0x4E5` bit 1; `0x5DA20` sets the full speed for those):
- crouched (`+0x4E5` bit 0): `0x5DBE0(peek)`; standing: `0x5DC30(peek)`. Peek is the axis × 1/128 (0 when not
  aiming). Target = crouched height (0, or 0.7 when `[0x1B9635]`) + peek × (1.1 − it) (`0x5DBE0`), or 1.1 − peek ×
  (1.1 − crouched) (`0x5DC30`). Both store `(target − height +0x3E4) / 0.1 × 0.0417`, 42% of the way.
- `0x623A0`–`0x62414`: that step held to ± the stand-crouch range / 15 (`[0x1B8DC0]`, `[0x1B8DC8]` with the 0.7
  height; set at start-up by `0xDB530`/`0xDB550`), then divided by the delta. The height gains speed × delta
  (`0x5F43F`), so it moves 42% of the way a *frame*: done in about 0.1 s at 60 FPS, quicker above.

`peek_time` (settings.toml, ms, default 150; 0 = the game's own): `src/common/peek.cpp` hooks `0x623A0` (target from
the step, an eased step toward it: a critically damped spring in ticks, at most the full range in twice the time) and
`0x6240B` (the eased step in place of the game's, after its limit and before the division). The spring starts from rest
when the height moved by other means (crouch, stand, collision, quick load).

## Plan: mouse look and movement done properly

Medal of Honor: Rising Sun was built on this engine, and its PC port's approach suits it:

- **Mouse look.** Add raw mouse counts straight to the player's yaw and pitch, in a mid-function `[[hook]]` in the
  look update, before the game integrates the stick. The game's own limits, wrapping and camera then apply, and the
  aim is 1:1 with no dead zone or turn-rate curve. Scale the turn by the zoom (field of view) so scopes slow it down.
  Move only the player whose `+0x750` is port 0.
  Hook sites, both after `0x5CFA0` so recoil still applies:
  - on foot, `0x6351A`: add to `+0x3E8` and `+0x3EC`
  - mounted gun, `0x62A4B`: add to `+0x528` and `+0x52C`

  The game's clamps and wraps run after the hook. Follow the game's invert setting (`0x1B8056`), and reuse its own
  zoom factor (above).
- **Keyboard movement.** Done: see "Movement" above.
- **Esc.** Done: the pause key (Escape) is B in the front end and Start in play and on the pause screen. The front
  end is "the shell's IStudio (`0x2FA430 + 0x18F4`) ran its input in the last 0.2 s" (`menumouse::FrontEnd`, set in
  the `0x51690` hook); kbm.cpp sends the pause action's Start as B there. On the main menu B opens "Quit the game?".
