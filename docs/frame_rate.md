# Frame rates above 60

`fps_cap` in `settings.toml`, PC Options > Display "Frame rate limit": 30, 60, 90, 120, 144, 165, 240 or 0
(Unlocked). The limit applies in play, including the pause screen and the PC Options page opened from it. Every other
frame (main menu, loading, movies, the end-of-level screens) is held at 60, or at the limit if that is lower
(`app::LimitFps`, an SDK addition, `sdk/LOCAL_CHANGES.md`). With vertical sync on, the monitor's refresh rate is the
most. Unlocked stops at 1000 FPS: the scene update stops everything that moves on frames under 1/64 tick (3840 FPS).

Code: `src/common/frame_rate.cpp` (clock, delta, the fixes), `src/game/hooks.cpp` (`0xA9690`, `0xA96C0`, `0xA8230`
overrides), `[[hook]]`s in `config/game.toml`. `MOHF_TIMING=1` logs once a second to `logs\mohf.log`:
`timing: <fps>, <ticks>/s (whole <n>/s), fine|whole ticks`. A steady run reports about 60 ticks a second at any rate.

## How the game keeps time

Names from the GameCube decomp (`Moh2.cpp` `GameLoop`, `main`; `scene_update.cpp`).

- A tick is a 60th of a second (59.94 Hz counted as 60). The frame clock `0xA96C0` returns the ticks since its last
  call; the frame loops (`0xA9050`-`0xA9380`) store `[0x1562CC] = ticks * [0x2EAAF0]` (1 on NTSC) after each present.
  The clock also hands the ticks as a float to `0x458C0` (the fader, `[0x1A7B10]`) and adds them to `[0x2FC2E0]`.
- The gameplay frame `0xA8230` (GameLoop, from `0xA9103`): delta = `[0x1562CC]`, times 0.1 while the slow-motion cheat
  runs (`[0x2FA35C] > 0`), at most 6. As a float it goes to input (`0x4B9B0`), scripts and cameras (`0x441B0`, the
  decomp's `Gameloop_Loop` / `BSUtilUpdate`: event queues, script timers in float time), the AI globals (`0x1B1A0`), the
  scene (`0x74B30`), the HUD (`0x89560`, `0x895B0`), the popups and subtitles (`0x85220`). Truncated to whole ticks
  (`0x9AC40`, `cvttss2si`) it goes to the level timer (`0x79DE0`, shell `+0x150`) and the pause screen (`0x71130`
  update, `0x71790` draw).
- The menu loops (`0xA7FD0`, `0xA8060`) hand the shell whole ticks (`0x7D000`/`0x7DAE0`, `0x7C850`/`0x79540`).
- The scene update (`0x74B30`, `CScene::Update`) clamps to 6 ticks and steps physics in slices of at most one tick and
  at least 1/64; a slice under 1/64 halts every moving object for that frame.
- The frame counter `[0x2FA32C]` (`GetFrameCount` `0xA8120`) counts frames. Its readers: same-frame caching in the AI
  globals (`0x1B1A0`), frame parity (`0x36120`, `0x36240`), a matrix re-orthonormalised every 32 frames (`0x6A7DC`).
  None measures time. `GetGameTime` `0xA8130` = frames / 59.94, read only by the shell (`0x79523`, `0x7C918`,
  `0x7C9A0`, movie play time); it runs fast after play at high rates. Left alone for now.

## What changes above 60

At a limit of 30 or 60, and outside play, the clock gives whole ticks as before (a 60 FPS frame is exactly one, never
0). Above 60, or unlocked, the clock measures each gameplay frame's real time (at most 6 ticks) and `0xA8230`'s
override writes it to `[0x1562CC]` as a fractional delta; the clock still returns whole ticks (remainder carried) to
the loops and `[0x2FC2E0]`, and the fader gets the fractional ticks. The first frame of play after a menu is still a
whole-tick frame.

Places that truncate the delta to whole ticks gave 0 on frames shorter than a tick. Found by a sweep of the whole
image for float arguments converted to integers (`fld [esp/ebp+n]` then `0x9AC40`, and `cvttss2si`), checked against
the decomp. Each gets whole ticks with its own remainder (`framerate::Whole`, keyed by object), by a `[[hook]]` right
after the conversion, in fine frames only:

| Hook | Where | What | Without it, above 60 |
|---|---|---|---|
| `0xA8474` | gameplay frame | level timer ticks | play time not counted |
| `0xA854E` | gameplay frame | pause screen update/draw ticks | pause screen fades stand still |
| `0x6EC6E` | thrown object begin update `0x6EBD0` | fuse `+0x2D0` (float) less whole ticks while `+0x314` | grenades never go off |
| `0x6DE04` | tank AI update `0x6DDB0` | path node refresh countdown `+0x7E8` (60) | tanks never refresh their path nodes |
| `0x5DDB5` | player sounds `0x5DC90` | landing sounds countdown `+0x73C` (1 or 10), took `(int)(delta + 0.5)` | above 120 the landing sounds never play |
| `0x74C3B` | scene update | collision exclusions (scene `+0x118`, 12-byte entries, float countdown `+8`) | excluded pairs never collide again |
| `0x432A5` | dynamic light update `0x43290` (vtable `0x12F9B8`) | animation frame `+0x94` (word), stepped by whole ticks; a one-shot light (template `+0x70` = 0) frees itself at its last frame (template `+0x72` frames). Found in play 2026-12-11 | explosion flashes (`0x96FE0` → `0x43760`, light `0x9BCE1511`) stayed lit for good, one more each grenade |

Found in play (2026-12-08), not by the sweep:

| Fix | Where | What | Without it, above 60 |
|---|---|---|---|
| `0x39FD0` override | animation blend weight step (`AnimWgtProcess`, cdecl (weight, frames)), from both channel updates (`0x39120`, `0x36950`) | stepped `while (i < frames)`: at least once a frame. Now whole steps, remainder per weight | blends ended early: soldiers snapped from standing to crouching to prone, first-person weapon animations cut short |
| `0x99596` hook | weapon update `0x99400` (players, NPCs, tanks), right after a shot (`0x98B50` adds the refire delay to the timer `+0x2D4`) | the firing frame's delta is never taken off the timer, so a shot takes delay + one frame: + 1 tick at 60. Adds `1 - delta` | automatic weapons fired faster (+0.25 tick a shot at 240) |
| `0x62F58` + `0x62F82` hooks | player controller `0x61B70`, in the air | the move (`+0x90`, `+0x94`) gains a fixed step each frame (input × 0.0918 × 0.1) before its length is held to 0.0918. Now the step × the frame's ticks (found in play 2026-12-12) | air control quicker (four times at 240) |
| `0x87C30`, `0x87DE0` overrides | typed mission text, landmark and time stamps (cdecl (delta)); timers `0x2EB018`, `0x2EB024` | a character once the timer passes 0.028 s, the timer reset and that frame adding nothing: every 3 ticks at 60. Now whole ticks, and a frame with none does not type | typed faster |

Checked and not needing a fix in the Xbox build: the jaw (lip sync) update `0x5BD90` takes a float (the GameCube one
took whole ticks). The dynamic light step does truncate (`0x43290`, missed by the first sweep; in the table above).
The other conversions the sweep found are angles, colours, sound
volumes and texture math.

## Not fixed, to watch in play

Per-frame code with no delta, from the decomp (the Xbox build may differ):

- Motion shake ramps by a fixed step each frame; camera shake adds a random jolt each frame (busier, not larger).
- Static objects on paths damp their turn rates by 0.6 each frame (`static_obj_attempt.cpp`): vehicles may turn
  differently.
- The popup message cooldown (`UpdateProximityTriggerStatus`, `g_PopUpMsgTimer--`) counts frames.
- Multiplayer: the respawn fire delay (`0x61E5C`, player `+0x1230`) truncates; split-screen is not a PC target.

Other engines of the time needed fixes for animation events, particles, AI goal timers and script polling;
Frontline's equivalents take float time as far as checked, but anything that runs too fast or stands still above 60
and not at 60 belongs here.

## Subtitles

Not a frame rate matter; found while testing (2026-12-08). Subtitles that translate German speech show; the regular
ones never do, with Subtitles on in Options. Xbox path (names from the decomp's `sound.cpp`, `pumhandler.cpp`):

- EA's sound library keeps user data callbacks in a table at `0x3F0130` (count byte `[0x3F00F6]`), registered by
  `0xBFEC0` only while the library is up (`[0x3F00F0]`). The game registers `0x7FCB0` (`_userdata_client`) at sound
  init (`0x7FE6C`, in `0x7FDF0`) and removes it at shutdown (`0x80AA9`).
- `0xBEF70` (cdecl (record, type)) delivers a record's queued blocks (count `+0x17`) to every callback: type 1 when a
  bank sound starts (`0xC45F8`, in `0xC44E0`), type 2 at bank load (`0xBE628`).
- `0x7FCB0` takes type 1: a block starting `SPIL` sets the speaker's face state (`0x66240`); else chunks `TBUS`
  (optional `+8`, colour `+0xC`, text `+0x10`), `LUMS` (count `+8`, optional `+0xC`, colour `+0x10`, offsets `+0x14`,
  strings `+0x28`, language `[shell+0x18EC]`, always 0) and `NYSL`. An optional subtitle needs `[0x2FA648] & 1` (shell
  `+0x218` bit 0, the Options toggle: shell messages 60 get, 65 set, `0x50637`/`0x5064F`).
- `DisplaySubtitle` `0x852D0` queues lines (list at `0x2EAB38`); `UpdateSubtitles` `0x85220` (from the gameplay
  frame) shows them through `0x840C0` (popup handler `[0x17C298]`, `0x83A80`).
- Conclusion (dev probe, 2026-12-08): the library and callback work (registered, about 1 in 7 bank sound starts
  delivers type 1 user data to it; the Subtitles bit is set). The regular dialogue's subtitle blocks (`LUMS`) come
  only as type 2, at bank load, which `0x7FCB0` ignores (it acts on type 1 only, as the decomp's does), so they are
  never shown: the game's own behaviour, also seen in emulator recordings (no subtitles for the openings of Your
  Finest Hour and Into the Breach). The subtitles that do show (translations, and optional German lines such as the
  smokers in Into the Breach) come another way. Nothing to fix.
