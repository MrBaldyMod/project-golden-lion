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
  - `[mouse] zoom_slowdown` eases that zoom scale: the mouse gets `scale ^ zoom_slowdown`. 1 is the game's own
    (a scope's 0.17), 0 no slowdown, the default 0.5 its square root (a scope's 0.41). The game's slowdown was too
    strong for a mouse.
  - it follows the game's invert-look option (per port in multiplayer, `0x2FB893 + port × 0x1C`), and the game's
    clamps and wraps still apply
  - only the player on port 1, found in the game's player list, is moved
- Elsewhere (menus, pause), the mouse moves the right stick instead. The hooks own the mouse while they run, and lose
  it after 0.25 s without a call; counts gathered meanwhile are dropped.
- The mouse is read from raw input while the cursor is captured. It is captured on focus or a click in the window,
  and released on Alt+Tab.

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
| Black / White | next / previous weapon | events to the player's script | WheelDown / WheelUp |
| RS click | melee attack | event to the player's script | F |
| LS click | center view | `0x16`: pitch set to 0 (`0x61CF5`) | Mouse3 |
| D-pad | sniper zoom, toggle HUD; browses menus | | arrows |
| Back | call HQ for hints | `0x17` (`0x896C5`) | Tab |
| Start | pause | | Escape |

In menus A selects (also Enter) and B goes back (also Backspace).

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
- **Keyboard movement.** Find how the move actions turn stick values into speed (dead zone, any byte quantisation,
  any length clamp). Then set each axis so full and diagonal movement come out at the intended speed, instead of
  ±1 per axis.
- **Esc.** Make it Back in menus and Start (pause) in play, using the game's own "in the front end" state.
