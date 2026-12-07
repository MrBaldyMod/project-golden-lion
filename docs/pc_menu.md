# PC options and the front end

## The front end (shell)

The menus run on EA's UI studio ("UIS", the GameCube decomp's `IStudio` / `UIStudio.c`), driven by compiled screen
files (`.SCR`) in `DATA/SHELL/shell.viv`.

- Shell object `CShellMenu` at `0x2FA430`; its studio (`IStudio`) at `+0x18F4`, whose first field points to the UIS
  info record; byte `+0x190C` is set while the studio runs (`0x79540`, called from the frame at `0xA80F7`).
  `IStudio` init is `0x514B0`, UIS init `0x4E620` (writes the magic `'UIS_'` at `0x4E6C9`).
- UIS info: `+0x24` current screen index (-1 none), `+0x2C` screen count, `+0x30` screens (12 bytes each, `+8` the
  screen's data).
- Screen data (the SCR as loaded): `+0` control count, `+4` controls (20 bytes: `+0` control state, `+4` map count,
  `+8` maps, `+0xC` event count, `+0x10` events), `+8` map count, `+0x18` object count. Control state: `+4` enable,
  `+8` / `+0xC` position in the shell's 640 x 448 space.
- Screen files by index: `0x146EE8` (0 `Master_Main`, 1 `Options_Main`, ... 44 entries); their textures in groups
  of (count, names, handles), e.g. the Options group at `0x146FA0` (handles at `0x1B8348`).

**Options screen** (`Options_Main.SCR`): 23 controls, 14 maps, 2 objects. Control 0 is the screen; it takes the
browse buttons. Items are controls 1, 3, 5, 7, 9 and 11, each followed by its highlight; the highlighted item has
enable = 1. From the highlights' positions:

| Item | Highlight at | Box |
|---|---|---|
| 1 | 4, 169 | Enigma machine (password) |
| 3 | 81, 321 | Enigma machine, lower (bonus / secret codes) |
| 5 | 160, 268 | Controller |
| 7 | 280, 214 | Audio |
| 9 | 372, 337 | folder (difficulty) |
| 11 | 428, 271 | Subtitles |

The blank radio above the Controller box (about 184, 205 to 282, 264) has no control.

**Main menu** (`Master_Main.SCR`): 37 controls, 31 maps, 2 objects. Control 29 is its own dialog (the Xbox's "free
blocks" question that can launch the dashboard). Backspace (B) on the main menu, while that dialog is not up, asks
"Quit the game?" (No first; Left and Right choose, Enter selects, Backspace or Escape is No). Yes closes the window,
the host's own exit.

## Title-safe area

`0x9AA50` (called from the screen object's setup, `0x9B54B` and `0x9B6C4`) keeps a border of 2.5% of each side (1.8%
in mode 3, `+0x50 == 3` and `+0x54 == 0`) for TVs: the screen object gets the inner rectangle at `+0x8C`..`+0x98`
(left, top, right, bottom), its size over the screen's at `+0x9C` / `+0xA0` and its left and top as floats at
`+0xA4` / `+0xA8`. The front end and the HUD draw inside it, which left black bars around the menus.
`src/game/hooks.cpp` overrides it and writes the rectangle the `tv_safe_area` setting asks for (off by default: the
whole screen).

## PC options (`src/common/pc_menu.cpp`)

- On the Options screen a paper label "PC OPTIONS" sits on the blank radio. Browsing left and right, it is the stop
  after the Controller box: Right (or Up) from the Controller box highlights it (a glow, and "PC Options" on the
  title plate), Right again goes on to the game's next box. Left from that box lands on it as well (the game moves
  to the Controller box, which is taken as the PC box at once), and Left goes back to the Controller box, as do
  Down, Backspace and Escape. Enter opens the page. While the box is highlighted or the page is up, the game gets no input from port 1
  (and none from the other ports), and after either closes it gets none until the buttons are let go.
- The page: a category bar at the top (Display, Sound, Controls, Keybinds), chosen with Left and Right; Down goes
  into the settings. Up and Down browse, Left and Right change a value (held, they repeat), Enter selects,
  Backspace or Escape leaves. The arrows, Enter, Backspace and Escape always work on the page, whatever they are
  bound to. A controller works too (d-pad or left stick, A, B, Start).
- The mouse (`docs/menu_mouse.md`): hovering a tab or row focuses it. Clicking a tab switches to it, clicking a row is
  Enter, and clicking its arrows changes the value. Clicking a slider's bar sets the value there. SELECT and GO BACK
  and the scroll arrows can be clicked too. The wheel browses and a right click leaves. On the quit question,
  hovering picks Yes or No and a click answers.
- Every change applies at once. Leaving the page writes the changed values into `settings.toml`, in place: other
  lines and comments stay, a missing key is added after its table's last key.

| Page | Setting | Key in settings.toml |
|---|---|---|
| Display | Display mode | `display_mode` |
| | Vertical sync | `vsync` |
| | Frame rate limit (30 or 60) | `fps_cap` |
| | TV safe area | `tv_safe_area` |
| Sound | Master volume (0 to 100%, steps of 5) | `master_volume` |
| | Speakers (automatic, stereo, 5.1, mono) | `audio_output` |
| Controls | Mouse sensitivity (0.1 to 5) | `[mouse] sensitivity` |
| | Zoom sensitivity (0 to 100%) | `[mouse] zoom_sensitivity` |
| Keybinds | each action: Enter, then a key or mouse button (it replaces the action's keys), Escape keeps the old ones; Reset all keys | `[controls]` |

Drawn with ImGui over the game (foreground draw list) in the frame's rectangle (16:9 or 4:3, as the renderers'
`BlitFrame`), with Bahnschrift, else Segoe UI or Arial, from the Windows fonts folder.

`logs\mohf.log` gets a `pc menu:` line each time the shell's current screen changes and each time the Options
screen's highlighted item changes.
