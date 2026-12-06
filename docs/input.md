# Input

## Keyboard and mouse today

`src/common/kbm.{h,cpp}` makes the keyboard and mouse a virtual controller on port 1, through the runtime's
`GameInfo` hooks (`window`, `message`, `pad`); no SDK change. Port 1 always reports a controller, so the game runs
without one; a real controller on that port still works.

- Keys are read while the game window has focus and set buttons and the left stick. The default keys are in the
  tables at the top of `kbm.cpp`.
- The mouse moves the right stick, from raw input, while the cursor is captured. It is captured on focus or a click
  in the window, and released on Alt+Tab.

This is a stand-in. Mouse movement goes through the game's stick handling (dead zone, turn rates), so it is not 1:1.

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

**Input manager** (initialised at `0x4B770`, updated at `0x4B7C0`): 4 entries of `0x938` bytes. Each holds a pointer
to its port's controller record and a copy of an action table (`0x231` dwords from `0x144660`).

## Plan: mouse look and movement done properly

Medal of Honor: Rising Sun was built on this engine, and its PC port's approach suits it:

- **Mouse look.** Add raw mouse counts straight to the player's yaw and pitch, in a mid-function `[[hook]]` in the
  look update, before the game integrates the stick. The game's own limits, wrapping and camera then apply, and the
  aim is 1:1 with no dead zone or turn-rate curve. Scale the turn by the zoom (field of view) so scopes slow it down.
  Find the player that the input manager gives port 1, so the hook moves only that player.
  Still to find in Frontline: the player's yaw and pitch fields, the on-foot look update, and the mounted-gun look
  update.
- **Keyboard movement.** Find how the move actions turn stick values into speed (dead zone, any byte quantisation,
  any length clamp). Then set each axis so full and diagonal movement come out at the intended speed, instead of
  ±1 per axis.
- **Esc.** Make it Back in menus and Start (pause) in play, using the game's own "in the front end" state.
