# Level stats and the star rating

PC Options > General > Level stats (`level_stats`, default off) shows the player's health and the share of the
level's enemies killed in play, in a box in the FPS counter's corner (below it when both are on; Metrics location
sets the corner for both). `src/common/level_stats.cpp`. Addresses are the Xbox NTSC build's, checked with
`tools/disasm.py`; names from the GameCube decomp (`CShellMenu::GetLevelStats`, `SetFinishedLevelData`).

## How the game rates a level

At the level's end the shell (`0x2FA430`) rates it (`0x7B880`, the decomp's `GetLevelStats`):

- kills = shell `+0x130` (this level's enemies killed; added to only by `0x79870`, called by the script built-in
  `UpdatePlayerStats` stat 3 when a soldier's script counts its death).
- count = shell `+0x10`, a byte, 1 if 0. Set once a level, at load (`0x43DA2`), from the level resource's `+0x25C`.
- percent = kills / count × 100, clamped to 0..100.
- health = the player's health as the level ends, stored by `SetFinishedLevelData` (`0x5D920`): player `+0x3E0`
  (script object) → `+0xC` (its `BSGO_Player`) → `GetScriptData` (vtable `+4`, `lea eax,[ecx+0x10]`), the first int.
- percent ≥ 95 (`0x1379F0`) and health ≥ 75 (`0x1379EC`): 3 stars (gold). percent ≥ 95 alone: 2. Else 1.
- Mission 7 (shell `+4`) is not rated.

## Which enemies count

The count is a fixed number per level, chosen by the level's designers, not the enemies that appear. Nothing
changes it during play:

- The script built-in `ModifyTotalKillableEnemyCount` (hash `F5DB6B1C`, `0x24FF0`) adds to `[0x18602C]`, which
  nothing else reads (the decomp's `g_iNumberOfEnemiesSpawned`, "Duplicate Creation: Ignoring for total enemy
  count"). The shell's count is not touched.
- So enemies that come later (alarms, mounted guns, reinforcements) don't raise the target, and each one killed
  counts toward it. Kills past the count are allowed; the percent stops at 100.

Whether a level's count covers its first enemies only, or includes some of the reinforcements, depends on the
number the level's designers put in its resource; the display shows it (`kills/count`).

## The display

- Read on the game thread after each gameplay frame (`levelstats::Frame` after `0xA8230`), drawn by ImGui with the
  FPS counter, only in play (`widescreen::InPlay`).
- `Health n%`: the raw health (100 is full), green at 75 or more, red below. `Enemies p% (kills/count)`: rounded
  down, so 95% shows only once the star's share is reached; green at 95 or more. No enemy part in an unrated level.
