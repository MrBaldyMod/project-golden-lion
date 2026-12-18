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
- On the pause page OPTIONS sits between CONTINUE and QUIT (in play only, while the game is paused). Left/Up and
  Right/Down step along CONTINUE, OPTIONS, QUIT. While OPTIONS is highlighted Enter opens the page, Backspace goes
  back to CONTINUE and Escape resumes the game. The mouse hovers and clicks it like the game's own items. Closing the
  page leaves OPTIONS highlighted. See "The pause page's OPTIONS" below.
- The page: a panel in the middle of the window (the art in `resources\menu\panel.png`, 2400 x 1600), 74% of the
  window's height (at most 92% of its width) on any screen shape; the game shows around it. Categories on the left
  (General, Display, Graphics, Audio, Controls, Experimental), the chosen one's options on the right, the focused
  option's description below them, the version (the newest git tag at build time, `tools/version.cmake`) at the top
  left. The page opens with the focus on the categories: Up and Down choose one (it shows at once), Right or Enter go
  into its options, Backspace closes. In the options Up and Down browse (the list scrolls to keep the focus in
  view), Left and Right change a value (held, they repeat), Enter acts (flips a switch, starts a key binding),
  Backspace goes back to the categories (Left too, on a key or the reset button). Q and E (the triggers) change the
  category anywhere and Escape (Start) closes. These keys always work on the page, whatever they are bound to. A
  controller works too (d-pad or left stick, A, B, Start, the triggers).
- Rows are choices (arrows each side of the value), switches (On / Off), sliders (a bar and the value) or keys. An
  option that depends on the one above it is indented under a corner line and dimmed while that one is off (still
  changeable). Controls has a Keybinds heading above the keys.
- The mouse (`docs/menu_mouse.md`): hovering an option focuses it, hovering a category lights it. A click picks a
  category, changes an option (its arrows, its switch, or the row as Enter), and a slider's bar or the scroll bar's
  thumb follows the pointer while the button is held (a click on the scroll bar's track pages up or down). The wheel
  scrolls the options and a right click closes the page. On the quit question, hovering picks Yes or No and a click
  answers.
- Every change applies at once. Leaving the page writes the changed values into `settings.toml`, in place: other
  lines and comments stay, a missing key is added after its table's last key.

| Category | Setting | Key in settings.toml |
|---|---|---|
| General | Field of view (60 to 120, steps of 5; applies at once) | `fov` |
| | Fixed FOV in scenes (switch, default on; cutscenes and mounted guns show 70: [input.md](input.md) "Field of view") | `fixed_fov` |
| | Mounted guns only (switch, default off; under Fixed FOV in scenes) | `fixed_fov_guns_only` |
| | FPS counter (switch; frames a second and frame time, `src/common/fps_display.cpp`) | `show_fps` |
| | Level stats (switch; health and the share of the level's enemies killed in play, `src/common/level_stats.cpp`, docs/level_stats.md) | `level_stats` |
| | Metrics location (Top left, Top right; after Level stats, not indented, for the FPS counter and level stats; dimmed while both are off) | `fps_top_right` |
| | Skip intros (On/Off; read at boot, so from the next launch) | `skip_intros` |
| Display | Display mode | `display_mode` |
| | Vertical sync (switch) | `vsync` |
| | Frame rate limit (30, 60, 90, 120, 144, 165, 240, Unlocked; in play, menus held at 60: [frame_rate.md](frame_rate.md)) | `fps_cap` |
| | Widescreen (4:3 or 16:9; [widescreen.md](widescreen.md)) | `widescreen` |
| | HUD position (Centre or Edges; under Widescreen) | `hud_edges` |
| | TV safe area (switch) | `tv_safe_area` |
| Graphics | Render resolution (50, 75, 100, 125, 150, 200% of the output height, shown with the lines drawn; applies at once, the renderers remake their targets after the next present) | `render_percent` |
| | Gamma (0.50 to 2.00, steps of 0.05, slider; 1.00 the game's own; the renderers fold `out = in^(1/gamma)` into the game's gamma ramp lookup at the present, so it costs nothing a frame and leaves the PC page and FPS counter alone) | `gamma` |
| | Anti-aliasing (Off, SMAA, SMAA + TAA; default Off; docs/antialiasing.md) | `smaa`, `taa` |
| | Sharpening, indented, active with SMAA + TAA (0-100%, steps of 10, slider) | `taa_sharpen` |
| | Async shaders (On/Off, default On; the renderer reads it at each present) | `async_shaders` |
| | Texture filtering (Off = the game's own, 2x, 4x, 8x, 16x anisotropic; applies at once, the renderer reads it for each draw's samplers) | `anisotropic_filtering` |
| | Bullet holes (512, 1024, 2048, 4096; from the next level start or load) | `max_decals` |
| | Blood (switch, default off; [blood.md](blood.md)) | `blood` |
| | Blood splats (128, 256, 512; under Blood; from the next level start or load) | `blood_splats` |
| | Bodies (Fade or Stay, default Fade; [corpses.md](corpses.md)) | `corpses` |
| Audio | Master volume (0 to 100%, steps of 5, slider) | `master_volume` |
| | Speakers (automatic, stereo, 5.1, mono) | `audio_output` |
| Controls | Mouse sensitivity (0.1 to 5, slider) | `[mouse] sensitivity` |
| | Zoom sensitivity (0 to 100%, slider) | `[mouse] zoom_sensitivity` |
| | Walk speed (10 to 90%, steps of 5, default 50, slider) | `[movement] walk_speed` |
| | Keybinds: each action, Enter or a click, then a key or mouse button (it replaces the action's keys), Escape keeps the old ones; Reset all keys | `[controls]` |
| Experimental | Atmosphere (switch; [lighting.md](lighting.md)) | `atmosphere` |
| | Volumetric fog (switch) | `volumetric_fog` |
| | Dynamic lights (switch) | `dynamic_lights` |
| | Shadows (switch; under Dynamic lights) | `contact_shadows` |
| | Ambient occlusion (switch) | `ssao` |

The Experimental tab shows a large red "UNFINISHED" at the bottom of the options zone: the per-level tuning
(lamps, atmosphere) isn't done for every level yet.

Drawn with ImGui over the game (foreground draw list), with Bahnschrift, else Segoe UI or Arial, from the Windows
fonts folder. Everything is placed in the art's units (2400 x 1600) by the zones of the art: categories 40, 210 to
573, 1220; options 602, 192 to 2369, 1348; description 608, 1376 to 2364, 1563; version 107, 60 to 494, 161
(`kCatZone`, `kListZone`, `kDescZone`, `kVerZone`). The PNG is read once on a worker thread (WIC), scaled there with
the Fant filter to the size the panel is drawn at (again when the window's size changes; made while the page is
still closed, so it is ready when it opens) and given to the renderer with `app::SetUiImage` (SDK, Direct3D 12 only).
Without it (no file, another renderer) the page draws a plain panel with the same zones.

`logs\mohf.log` gets a `pc menu:` line each time the shell's current screen changes and each time the Options
screen's highlighted item changes.

## The pause page's OPTIONS (`src/common/menu_mouse.cpp`)

The pause screen (`pausescr.scr` in each level's `level.viv`) has a page list C1 (`+0x74` the index: 0 CONTINUE C2,
1 QUIT C3; `+0x78` the index it painted last), up while C1 is enabled and the abort question C5 is not. Its browse
handlers (events 2/4 back, 3/5 forward) step the index, clamped to 0..1, and when it differs from `+0x78` play the
move sound (game message `0x212`) and repaint: the highlighted text red (230, 60, 60, 254), the other grey (100, 100,
100, 254), and the highlighted one's alpha pulses (1 to 0.4 and back).

- Text colour: each item's text record is at its state `+0x74` (script function 7, subfunction 0, `0x52D20`, writes
  r, g, b, a as floats 0..255 at `+0x14..+0x20`). The text draw (`0x52A40`) multiplies it by the parents' colour
  (control state `+0x3C..+0x48`) and halves the alpha (`0x12D750` = 0.5), sets the font's colour (`0x45B10`: font
  `+0x1C` and font data `+0x20`) and prints (`0x45AC0`).
- The pulse is a UIS rate on action `0x24`, the control's alpha at state `+0x48` (`0x4F850` maps actions to state
  offsets). UIS info `+0x40` rate slots, `+0x44` count, `+0x48` rates of 52 bytes (`+0x14` state, 1 to drop it, as
  the script's unrate does; `+0x18` control, `+0x30` source).
- OPTIONS is printed by the font print hook right after QUIT, with the same font, on CONTINUE's line, centred between
  the two items' centres. Its colour is worked out the same way; highlighted, it is red and its alpha pulses like
  the game's items.
- Highlighted, CONTINUE and QUIT are printed grey: the font print hook sets the font's colour just before they print
  (their colour worked out as above, without the pulse). Nothing in the game's state changes: its index stays where
  it was and the highlighted item's pulse runs on unseen. (Writing their text records and dropping their UIS rates
  instead tinted the whole screen after about a second and cost frames.) OPTIONS is entered with a browse event
  towards the other item (for the sound). Leaving it moves the game's index with one browse event; when the index is
  already the target, `+0x78` is first set to the other item so the event repaints it and plays the sound.
