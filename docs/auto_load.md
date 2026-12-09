# Loading the last game at launch

The game has no profiles. Its progress (missions and levels open, medals, records) is one block of `0x18E4` bytes in
the progress object at `0x2FA430`. A saved game is a copy of that block. At each launch the block starts fresh (only
D-Day open) until a game is loaded from the mission log. With `auto_load = true` in `settings.toml` (the default; not
on the PC Options page), the game last used is loaded once at launch, the way the mission log's Load does it. With no
saved games, the game starts fresh as before. Code: `src/common/auto_load.{h,cpp}`, overrides in `src/game/hooks.cpp`.

## Saved games

- On the hard disk: `hdd\E\UDATA\4541001a\<folder>\game.xsv` (with `SaveMeta.xbx` and `saveimage.xbx`). The folder
  name comes from XCreateSaveGame.
- `game.xsv`: a `0x18`-byte header, then the progress block and a 20-byte signature
  (XCalculateSignature), checked on load.

## The save manager

The progress object's `+0x1910` points to it. It is made in the front end's setup.

| Offset | |
|---|---|
| `+0x30` | the current device: 0 the hard disk, 1-8 the memory units |
| `+0x44` | the memory unit slots (16 bytes each) |
| `+0x48` | the devices (9, `0x24` bytes each; `+8` the drive, empty when not there) |
| `+0x4C` | the saves found on the current device: 120 entries of `0x208` bytes. `+0` the folder (char[`0x104`], a guest path ending in `\`), `+0x104` the name (wide, 128 characters), `+0x204` set when filled |

Functions (thiscall on the save manager unless noted):

| Address | |
|---|---|
| `0x787E0` | makes the device and save tables |
| `0x785F0` | finds the memory units |
| `0x78220` | (device): selects a device; false if it isn't there |
| `0x783D0` | (): lists the saves on the current device (`0x77B10`, XFindFirstSaveGame/XFindNextSaveGame); returns how many |
| `0x78400` | (index, dest, size): reads `game.xsv` of an entry into dest, checks its signature |
| `0x78910` | writes `game.xsv` (from SaveGame; arguments not worked out) |
| `0x7A480` | progress (device): selects the device and lists its saves |
| `0x7DE50` | progress (device, index, …): SaveGame |
| `0x7DEE0` | progress (device, index): LoadGame, the mission log's Load. Reads the block over the progress object, then checks its checksum (`0x7D730` against `+0x18E0`) |
| `0x7D250` | progress (): called by the script after a load that worked |

The script built-ins that call SaveGame and LoadGame are in the big switch around `0x50783` and `0x507AC`.

## The front end's setup

`0x7DAE0` (thiscall on `0x2FA430`, one argument, from `0xA8040`) runs each time the front end is set up. It first
calls `0x7D000`, which copies progress carried over in the loader data (the buffer from `0x7C5A0`, flag at `+0x2218`; probably `Z:\MohLoader.bin`, which is `0x221C` bytes) and
sets `+0x18F0`. It starts the shell's studio (`0x514B0`), makes the save manager and finds the devices (`0x7DC80`),
then opens the studio's first screen (`0x515C0`, thiscall on the studio `0x2FA430 + 0x18F4`; 0, screen: `0xF` the main
menu). The main menu's script reads the progress as it opens (the next mission's pistol shows only when there is
one), so the load is done just before that call (an override of `0x515C0`, for the shell studio only; it was after
`0x7DAE0` at first, and the pistol then showed only after leaving the main menu and coming back):

1. The first time in a run only, and only when no progress was carried over (`+0x18F0` is 0).
2. Select the hard disk (`0x78220(0)`) and list its saves (`0x783D0`).
3. Pick the save:
   - The save last loaded: its folder name is in `hdd\last_save.txt`, written each time LoadGame works (an override
     of `0x7DEE0`, also used by the mission log).
   - The save last written: the newest `game.xsv` (host file time, through `kernel::ResolvePath`).
   - The newer of the two is used: the record file's own time against the newest `game.xsv`. A save made after a
     load wins, and so does a load made after a save.
4. Call `0x7DEE0(0, index)`. If it worked, `0x7D250()` follows, as the script does, but later: it applies the game's
   sound options (`+0x28` effects, `+0x29` music, `+0x2A` speakers) through the object at `[0x1B9630]`, which is still
   null at this point (calling it there crashed at `0x7B26E`). It runs on the first front end frame (studio input
   `0x51690`) where that pointer is set.

`logs\mohf.log` gets one `auto load:` line at launch (what was found and picked, or why nothing was loaded) and one
each time a game is loaded.

## Status

2026-12-09, confirmed in play: the save is loaded at launch; saving from the mission log offers the loaded game; with
no saves the game starts fresh. Not checked yet: back in the front end after a level, nothing is loaded again (the
`+0x18F0` check and the once-a-run flag should see to it).
