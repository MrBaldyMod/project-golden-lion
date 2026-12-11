# The mouse in the menus

Every hit area is a box marked out by hand in the game with the dev build's box editor (`kBoxes` in
`src/common/menu_mouse.cpp`, from `menu_boxes.toml` beside the dev exe). Nothing is placed from the screens' data.

## What it does

- A pointer (an arrow drawn with ImGui, sized to the picture's height) shows in the front end and on the pause
  screen. It hides in play and during movies, and when a key is pressed. Moving the mouse brings it back.
  Each time it shows again (a menu opens, or the mouse moves after a key), the cursor starts at the window's centre
  (`Recentre`). That move is not taken as a hover, so the highlight stays where it was.
- Hovering a box highlights its option the way the d-pad would. A left click selects it (moving the highlight there
  first if needed). A click outside the live boxes does nothing, also on screens without boxes.
- A box is live only while its option shows and can be chosen (a question's yes/no only while the question is up,
  the screen under it not then; see "Boxes" below). Boxes that are not live are not hit.
- A right click goes back (B). On the main menu it asks to quit. On the pause page it moves to CONTINUE and
  selects it. On the PC box it leaves the box.
- The wheel browses up and down.
- On the PC options page and the quit question, every row, tab, arrow, slider bar, scroll arrow and the
  SELECT / GO BACK hints can be hovered and clicked. Clicking a slider bar sets the value at that point. The wheel
  scrolls, and a right click closes the page.
- While the pointer is up, the keyboard's mouse bindings (fire, etc.) and the mouse-as-right-stick are off
  (`kbm::KeyboardPad`). They come back 0.2 s after the menus stop running.

## When the pointer is up

The front end and the pause screen both run EA's UI studio (UIS). Each studio has an IStudio, whose input step
`0x51690` (thiscall, ecx = the IStudio) runs once a frame while its menu is up. The override notes the time of each
run. The pointer is up while one ran in the last 0.2 s (`kMenuSeconds`), or while the PC page is up. Movies play
synchronously and play doesn't run the studios, so neither shows the pointer. Nothing is per screen.

| | Address |
|---|---|
| Shell IStudio (CShellMenu) | `0x2FA430 + 0x18F4` |
| Pause object / its IStudio / paused byte | `0x2FA370` / `+0x70` / `+0x6C` (`0x70B70`) |
| Port that paused the game (-1 any) | `0x1479DC` |
| IStudio input step | `0x51690` |
| `UISProcessEvent(info, port + 1, button, count, float* values, all)` | `0x4F0B0` |
| Transform callback `(action, transform)`: 1 begins a control, 2 ends it; transform = state + 8 | `0x51C10` |
| Font print, thiscall ecx = font, `(float x, float y, char* text)` | `0x45AC0` |
| Font measure `(font data = [font + 0x24], text, &x, &y, &w, &h)` | `0x9A820` (jmp `0x9A4C0`, which is not a function entry) |

Studio buttons (as `0x51690` maps the pad): Back 1, d-pad Up 2 / Down 3 / Left 4 / Right 5, B 6 and 9, A and
Start 7, X 8, White/Black/LT/RT/LS/RS 10–15, stick axes 16–19.

## Boxes

Each box (`UserBox`: name, screen signature, kind, values, shell rectangle) is tied to its option's place in the
screen script's state. The screen signature is its control, map and object counts; the scripts are the `.SCR` files
in `DATA\SHELL\shell.viv` (the pause screen's `PauseScr.scr` is in each level's archive). The byte code is the
GameCube decomp's `UISStack.c` machine (little-endian on Xbox; `call` targets are offsets from the screen data, branch
offsets are popped and taken from the next instruction).

| Screen (file, controls) | Kind | Where its option is |
|---|---|---|
| Main menu (`Master_Main`, 37) | `kMainItem` | C0 `+0x74`, Left/Right, wraps over 6: 0 Options, 1 multiplayer (no box), 2 Play, 3 the pistol (next mission; live while C13 `+0` is set), 4 records, 5 Gallery. Not live while the menu's own dialog (C29) is enabled. |
| Mission log (`MissionLog`, 243) | `kMission`, `kLevel`, `kSave` | See the table below. Not live while the question (C222) is enabled. |
| | `kLogAnswer` | C222 the yes/no question (new game, ...), enabled while it is up: `+0x70` 0 yes (C227), 1 no (C228), Left/Right. |
| Options (`Options_Main`, 23) | `kItem` | Enable flags: C1 passwords, C3 bonus, C5 controller, C7 audio, C9 difficulty, C11 subtitles; the PC box (`kPcBox`). The passwords box holds the bonus box; the smaller wins. |
| Bonus (`opt_SecretCodes`, 41) | `kBonus` | C0 `+0xD8`, Up/Down, wraps over 10 and skips the codes not unlocked. C0 `+0x7C` is an array [2][10], data from `+0x88`: `[0][code]` (`+0x88 + 8 * code`) is 1 once unlocked; a box is live only then. The script names only 9 codes (MOHton Torpedo to Snipe-o-Rama); slot 9 has no name and no box. |
| Controller (`Controller_Main`, 26) | `kControllerOpt` | C0 `+0x78`, Left/Right, wraps over 5: 0 controls (C1), 1 invert (C5), 2 crosshairs (C8), 3 grenade cooking (C11), 4 vibration (C14). |
| Audio (`opt_Audio_Main`, 19) | `kAudioOpt` | C0 `+0x78`, Left/Right, held at 0..1: 0 effects (C1), 1 music (C4). |
| Subtitles (`Subtitle`, 4) | `kToggle` | One option: select flips C0 `+0x74` (on/off). A click on the box sends select. |
| Difficulty (`opt_Difficulty`, 20) | `kItem` | Enable flags: C7 easy, C4 normal, C1 hard. |
| Personal records (`PersonalRecords_Main`, 15) | `kItem` | Enable flags: C2 medals, C4 stats. |
| Medals (`PR_Medals`, 33) | `kMedal` | C0 `+0x78`, all four buttons: 0 C1, 1 C2, 2 and 7 C9 (the middle one), 3 C3, 4 C4, 5 C5, 6 C6, 8 C7, 9 C8. The page has no select event: a click does nothing more than the hover. |
| After a level (`SaveContinueReplay`, 36) | `kReturn` | C0 `+0x7C`, Up/Down: 0 save (C18), 1 continue (C17, skipped while C0 `+0x80` is 0; its box only live then), 2 replay (C16), 3 return to the menu (C15). Live while C0 `+0x8C` is 0. |
| | `kReturnAnswer` | The continue-without-saving question, up while C0 `+0x8C` is 1: `+0x94` 0 yes (C2), 1 no (C1), Up/Down. |
| Pause (`PauseScr`, 16) | `kItem` | The two lists below ("The pause screen"): the page's CONTINUE (C2), OPTIONS, QUIT (C3) while the page is up, the abort question's yes (C7) and no (C6) while it is. |

The `kItem` screens are browsed with the learned moves ("Moving the highlight"); their highlighted item is the
control whose enable flag (state `+4`) is set, found among the controls the screen's handlers highlight (`Analyse`:
controls with a select event, and the controls a handler's call sets the enable flag of).

The index kinds move the index straight to the box: browse events are sent one after another within one frame,
reading the index after each, until it is the box's (`StepTo` for the main menu and the mission log, `IndexGo` for
the others). In a list (one pair of buttons) `IndexGo` steps towards the target's index. The boxes' places are no
guide there: from Controller's crosshairs to grenade cooking, down and left on screen, Left led away and the steps
swung between two options. On the medals grid it tries first the buttons that point from the highlighted option's
box towards the target (or the last button that moved it, where the highlighted option has no box). A button that
leaves the index where it was is not tried from there again. The scripts' handlers run at once, so the steps between never show.

## The pause screen

The pause screen highlights by colour, so its two lists are in a table (`kKnown`): the page's index at C1 `+0x74`
(0 CONTINUE C2, 1 QUIT C3) and the abort question's at C5 `+0x70` (0 C7, 1 C6). A list counts while its control is
enabled. The page's OPTIONS (between CONTINUE and QUIT) is an extra item: moves on that page go straight to the item
(`PauseGo`); the wheel steps along CONTINUE, OPTIONS, QUIT. See docs/pc_menu.md. The PC box on the Options screen is
an extra item too, entered as Right from the Controller box is.

## Reading a screen

The pointer reads the screen's data from the studio's UIS info (`+0` magic `'UIS_'`, `+0x24` current screen, `+0x2C`
screen count, `+0x30` screens of 12 bytes: `+0` group, `+2` id, `+8` data; `+0x50` modal count, `+0x54` modals of
40 bytes). A screen's data has the control count at `+0`, then controls of 20 bytes each: state, map count, maps,
event count, events. Shell space (640 × 448) goes to the picture through the screen object's title-safe rectangle
(`0x9AA50`: `+0x58` width, `+0x5C` height, `+0x8C..+0x98` the rectangle), so the TV safe area setting is followed.
The picture is fitted in the window as the renderers' `BlitFrame` fits it. Where boxes overlap, the smallest one
holding the pointer wins.

The mission log's state:

| Screen | State |
|---|---|
| Main menu (`master_main`, 37 controls) | C0 `+0x74` the index, Left/Right step it, wrapping over 6: C1 Options, C17 multiplayer, C4 Play, C13 the pistol's place, C7 records, C10 Gallery. C13 is skipped while it is inactive (its state `+0`). `+0x80` is set while a choice opens. |
| Mission log (`missionlog`, 243 controls) | C0 `+0x74` the page: 0 is the missions or a mission's levels, 1 is the game list. Left and Right both switch it, and its helper enables C2 or C217 to match. |
| | C2 the missions: `+0x78` the mission, `+0x7C` 1 while the list shows (0: a mission's levels), `+0x80` an array (1 dimension, 7) of the missions that can be chosen (values from `+0x88`). Up/Down step it and skip those that can't be chosen. |
| | C3, C32, C61, C90, C119, C148, C187 the missions' level lists: `+0xA0` the row, `+0x84` an array of 5 (values from `+0x8C`). Missions 2 to 6 start with their briefing, and D-Day has none. |
| | C217 the game list: `+0x74` the index (save, load, new, delete). |

Only the boxes that apply now are live:
- The missions show while the mission list does, and only missions that can be chosen.
- A mission's level rows show while it is open. Box row n is the n-th entry that can be chosen, because the list
  shows only those. D-Day's flags are `0 1 1 0 0`: its briefing slot is empty.
- The four game boxes are live while the question is not up; the yes/no boxes only while it is.
- The multiplayer figurines have no box (keyboard and controller still reach them).
- A move on the main menu goes the way round whose items in between cost least: the pistol (while live) 10, the
  figurines 1, the rest 0; the shorter way on a tie. Highlighting the pistol even for one step starts its animation.
- Only the box it lands on sounds. Menu sounds start through `0x7F780` (cdecl, one argument: a request record,
  `+0` type, `+4` sound; overridden in hooks.cpp). While each browse step of a move is sent, the starts are held back
  (the call returns -1, as a failed start does); when the index reaches the box, the requests held during the last
  step are started again from copies (`0x40` bytes each). Steps in between make no sound.

`logs\mohf.log` gets a `menu mouse: mission log ...` line whenever its page, mission, flags or rows change.

## Moving the highlight

The studio is sent the same events a controller would, through `UISProcessEvent` from the game thread, one browse
event per frame. Where a button leads is learned as it is used: for each (screen, item, button) the item that ends
up highlighted is remembered. A breadth-first search over those moves picks the next button. Without a known
path, it tries the untried button that points most toward the target. A button that changes nothing 3 times is
dropped (`kDeadAfter`). After an event, the code waits for the highlight to change for up to 30 frames
(`kWaitFrames`), because scripts ignore input while they animate. It gives up after 30 steps (`kMaxSteps`).

Hover moves the highlight only when the mouse has moved, so a still pointer leaves the keyboard and controller in
charge.

## Debugging

- `logs\mohf.log`: a `menu mouse: screen ...` line the first time each screen is analysed.
- `menu mouse: pointer shown` / `hidden: ...` each time the pointer shows or hides, with the reason (no menu, a key
  was pressed, the window is not in front, the cursor is outside the window).
- The pointer follows the Windows cursor, which `kbm` clips to the window while it has the mouse. At launch the
  window can take the mouse before it has a size. A clip to that empty rectangle pinned the cursor, and the
  pointer, to the top left corner, so an empty clip is skipped and tried again with the next mouse input.
- Dev build: F10 draws the current screen's live boxes, and the box editor's saved boxes (green, named) for the
  menu showing now; none in play. Live boxes are light blue, the highlighted one green, the one under
  the pointer yellow, and the target red.

## Limits

- Screens without boxes take only right click = back and wheel = up/down: password and secret code entry, the
  save / load / delete slot screens, the custom controller layout, player stats, the gallery, the briefing, the
  multiplayer screens and the main menu's own dialog. Boxes for them can be made with the box editor and added to
  `kBoxes`, one screen at a time (each needs its option's place in the script found first).
