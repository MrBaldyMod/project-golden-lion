# The mouse in the menus

> **In progress.** The main menu and the mission log use boxes marked out by hand in the game (the dev build's box
> editor) and set the game's own selection directly. The other screens still use the first pass described under
> "A screen's items" and "Hit areas" until their boxes are made.

## What it does

- A pointer (an arrow drawn with ImGui, sized to the picture's height) shows in the front end and on the pause
  screen. It hides in play and during movies, and when a key is pressed. Moving the mouse brings it back.
  Each time it shows again (a menu opens, or the mouse moves after a key), the cursor starts at the window's centre
  (`Recentre`). That move is not taken as a hover, so the highlight stays where it was.
- Hovering an item highlights it the way the d-pad would. A left click selects the item under the pointer. If no
  item is highlighted yet, it first moves the highlight there and then selects. On a screen with no known items, a
  left click is A.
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

## A screen's items

After the studio's input step, the override reads the studio's UIS info (`+0` magic `'UIS_'`, `+0x24` current
screen, `+0x2C` screen count, `+0x30` screens of 12 bytes: `+0` group, `+2` id, `+8` data; `+0x50` modal count,
`+0x54` modals of 40 bytes). A screen's data has the control count at `+0`, then controls of 20 bytes each: state,
map count, maps, event count, events. Events are 8 bytes (u16 flags, u16 id, u32 code): flag `0x8000` is an event
and `0x4000` a hint; id `0xFFFF` is a link to a child. A map is (condition, count, actions), and an action is
8 bytes (u16 type: `0xFFFF` child control, 0 polygon, 7 text; s16; u32 data).

Items are found from the data, once per screen (the screen's signature is control count, screen id and group):

- Controls with a select event (id 7 or 0) are items.
- So are the controls the screen's scripts highlight. Every event handler's byte code is followed through its calls.
  A call whose function sets the enable flag of the control it is passed (`push 1; stind 4 -3`) marks the passed
  control (`lea OFF slot`, OFF relative to the handler control's state) as an item. Only the innermost of nested
  items is kept.
- The highlighted item is the one whose enable flag (state `+4`) is set. If none or more than one is set, there is
  no highlighted item.
- The pause screen (`pausescr.scr` in each level's archive) highlights by colour, so its two lists are in a table:
  the page's index at C1 `+0x74` (0 → C2 CONTINUE, 1 → C3 QUIT) and the abort question's at C5 `+0x70`
  (0 → C7, 1 → C6). A list counts while its control is enabled.
- The pause page's OPTIONS (between CONTINUE and QUIT) is an extra item, placed where it was printed. Moves on that
  page go straight to the item (`PauseGo`); the wheel steps along CONTINUE, OPTIONS, QUIT. See docs/pc_menu.md.
- The PC box on the Options screen is an extra item (`pcmenu::BoxRect`). It is entered as Right from the Controller
  box is.

## Hit areas

An item's area is the bounding rectangle of what it draws, worked out each frame from the live data. Nothing is
fixed per resolution:

- Polygons: each polygon record has 4 vertices of (u, v, x, y, z, colour) from `+8`. These are placed through
  each control's position (`+8`, `+0xC`), pivot (`+0x14`, `+0x18`) and scale (`+0x2C`, `+0x30`), up the parent
  chain. Hidden ones count too, because a highlight is often hidden until its item is highlighted. Rectangles that
  every item shares (a common frame) and backdrops over 60% of the screen are dropped.
- Text: the font print override records each string with the control being drawn (from the transform callback)
  and measures it with the game's own measure function. This covers items that are only text.
- Shell space (640 × 448) goes to the picture through the screen object's title-safe rectangle (`0x9AA50`: `+0x58`
  width, `+0x5C` height, `+0x8C..+0x98` the rectangle), so the TV safe area setting is followed. Text is in the
  guest's screen pixels. The picture is fitted in the window as the renderers' `BlitFrame` fits it (16:9 or 4:3,
  centred).
- Where areas overlap, the smallest one holding the pointer wins.

## Screens with hand-made boxes

The main menu and the mission log have box tables (`kMainBoxes`, `kLogBoxes`) in shell space, made with the dev
build's box editor. Each box is tied to the screen script's own selection index, read from the controls' state:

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
- The four game boxes are always live.
- The multiplayer figurines are left out (keyboard and controller still reach them).
- A move on the main menu goes the way round whose items in between cost least: the pistol (while live) 10, the
  figurines 1, the rest 0; the shorter way on a tie. Highlighting the pistol even for one step starts its animation.
- Only the box it lands on sounds. Menu sounds start through `0x7F780` (cdecl, one argument: a request record,
  `+0` type, `+4` sound; overridden in hooks.cpp). While each browse step of a move is sent, the starts are held back
  (the call returns -1, as a failed start does); when the index reaches the box, the requests held during the last
  step are started again from copies (`0x40` bytes each). Steps in between make no sound.

Hovering a box moves the selection straight to it. The browse events are sent one after another within one frame,
reading the index after each, until it is the box's. The script's handlers run at once, so the steps in between
never show, and each list's own skipping rules still apply. The page is switched first when needed. A click on the
selected box sends select.

`logs\mohf.log` gets a `menu mouse: mission log ...` line whenever its page, mission, flags or rows change.

On the other screens, a browse step that moves the highlight as its handler runs is followed by the next step in the
same frame. A step that doesn't show at once is waited for frame by frame, as before.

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

- `logs\mohf.log`: a `menu mouse: screen ...` line the first time each screen is analysed, with its items, and
  `menu mouse: text ...` for the first few strings measured.
- `menu mouse: pointer shown` / `hidden: ...` each time the pointer shows or hides, with the reason (no menu, a key
  was pressed, the window is not in front, the cursor is outside the window).
- The pointer follows the Windows cursor, which `kbm` clips to the window while it has the mouse. At launch the
  window can take the mouse before it has a size. A clip to that empty rectangle pinned the cursor, and the
  pointer, to the top left corner, so an empty clip is skipped and tried again with the next mouse input.
- Dev build: F10 draws the current screen's hit boxes. Items are light blue, the highlighted one green, the one under
  the pointer yellow, and the target red.

## Limits

- Screens with no detected items get only click = A, right click = back and wheel = up/down. These are the
  password and secret code entry, the save / continue / replay screens, the custom controller layout, the medals
  page and the multiplayer setup screens. They can be added to the table one at a time.
- Rotation of controls is ignored (no menu item found so far is rotated).
