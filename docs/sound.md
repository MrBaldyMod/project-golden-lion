# Sound: gunshots cut off

In big fights (D-Day most of all, other levels too, at any frame rate) the player's gunshots were cut off partway,
the M1 Garand and the mounted machine guns most noticeably; a mounted machine gun cut its own shots off even with few
enemies around. This is the game's own sound design, the same on the console. `gunfire_tails` changes it for the
player's shots.

## EA's sound library

The game's sound init (`0x7FDF0`) gets the library's options (getopts `0xBD350`, defaults written once by `0xC0720`
into `0x3EFEE8`), changes a few (`+0x20` 0x200, `+0x28` 8, `+0x48` 5, `+0x3F` 0, `+0x31` from `+0x0A`) and sets them
(setopts `0xBD3D0`, clamped in `0xC0800`) before the library starts (`0xBD430`). Names and logic from the GameCube
decomp (`sound.cpp`, `soundschedule.cpp`, `weapon.cpp`, `src/ea/saems*.c`, the `SNDVOICEI_alloc` draft); the Xbox
code matches.

Voices: three pools in one table (`[0x3F015C]`, `0x88` bytes a voice, total at `0x3F00F8`), sized by options
`+0x32` (192, sounds flagged 0x400), `+0x31` (0, flag 0x10) and `+0x2E` (32 software mixed voices, flag 4; limit 64).
`0xC0600` gives a sound's flags their pool. Voice `+0x00` handle, `+0x2A` priority, `+0x2C` start time (the library's
100 Hz clock `[0x3F00FC]`), `+0x65` state (0 free, 1 playing, 2 ending). The allocator `0xC2390` (count, priority,
handle out, first, last) takes free voices, then steals the lowest priority below the new sound's, oldest first, and
fails with -9 at `0xC26F9`. In play (with 64 software voices, 256 in all) no voice was ever stolen or refused: the
voice count is not the cause.

The 192 voice pool is the Xbox's hardware voices: EA plays those sounds on DirectSound buffers of their own (data set
with `SetBufferData`, then `SetLoopRegion` and `SetCurrentPosition(0)`, at `0xC5D06` and `0xC674E`; `Play` at
`0xC1143`, `0xC5D89`, `0xC6808`; `Stop` at `0xC0BB6`, `0xC10D6`; `GetStatus` polled at `0xC12C8`; positions read at
`0xC3F84` and `0xC5763`). The software mixer's six looping output buffers are made at `0xC03F5`.

The game's sound schedule (100 records) drops a new sound when full; it never cuts one.

## Event 9

An AEMS event runs as an instance of a module, a graph from the sound bank. A trigger reaches every live instance of
the modules that listen to it, not only a new one (decomp `SNDAEMSI_stufftrigger`). An instance is destroyed when its
end component's first input goes above 0 (`0xBC860`, at `0xBC924`) or by a destroy component (kind 28, `0xBC950`, in
the component table at `0x15D970`); the destroy (`0xBBEB0`, cdecl: module, id) stops its sounds through SNDstop
(`0xBEE70`, at `0xBBF97`).

`CWeapon::FireBullet` sends AEMS event 9 (no parameters) through `AEMS_SendEvent` (`0x7F780`) at `0x991C7`, then the
shot's own event 1 at `0x991D1`, for every shot of every soldier. The gunfire modules end gunshots still sounding on
it, which keeps room in them: a module's instances are limited (`SNDAEMSI_createinstance` `0xBC970`; -9 at `0xBC98D`
when the live count at `[module+0x10]+4` reaches the slots at `[module+2]`), and a new sound then does not play.

In a D-Day test about 5,900 gunshots were stopped 80-550 ms into sounds of 300-1200 ms, all from that destroy, in
groups of 3-4 voices of the same age (one shot's layers), up to 120 a second in the beach fight.

Not sending event 9 for other soldiers' shots was tried: the gunfire modules filled (modules of 24, 10 and 3
instances) and new shots went silent.

## gunfire_tails

`gunfire_tails` (settings.toml, default true; false is the console's behaviour). `src/common/gunfire.cpp`. Event 9
is sent as before; the player's own last 8 shots are kept while they sound:

- `0x9906F`: whether the shot is the player's (eax = the owner's `AsPlayerObject`, vtable `+0x98`).
- `0x991D6`: eax is the AEMS instance id of the shot's event 1; a player's shot is kept (a ring of 8).
- `0xBBEB0` (entry, on_true `ret`): a kept id with a bank sound still playing is not destroyed. Not when its bank is
  removed (the call from `0xBC7A0`). Layouts: module `+2` slots, `+4` components, `+0x10` instance list (`+0` array,
  `+4` live); instance `+0` id, `+8` first component; component `+0` definition (kind at `+4`), a player (kind 4)
  `+0x10` out, `+0x1C` voice handle, `+0x2C` sound (bank sounds 0x4000-0x7FFF); component size at
  `0x15D970 + kind * 8 + 5`.
- `0xBCEB0` (the module update's entry): a kept instance whose sounds ended, or kept 5 s, is destroyed by calling
  `0xBBEB0`, in case its module asked only once.
- `0xBC970` (createinstance's entry; bank, module, id): a full module holding a kept shot ends the oldest kept one
  first, so the new sound plays.
- A quick load forgets the kept ids (AEMS instance ids go back to the save's).

Confirmed in play 2026-12-10 (about 10 minutes): the Garand was never cut off, the mounted machine gun no longer cut
its own shots, shots sound clearer. 855 shots were kept, all in one module (24 instances), which was never full;
none had to be ended for room. Other modules (3 and 10 instances) were full at times, up to about 30 times a second
in the heaviest fighting, maybe one or two Thompson shots missing; their instances are never kept.

Compared 2026-12-10 with `gunfire_tails = false` (D-Day, about 5 minutes of fighting): about 4,500 sounds not played
for full modules, 1,600-2,100 a minute in the heaviest fighting (peak 74 a second), against 1,200-1,800 a minute from
the busiest module alone with it on (that log was capped at 40 lines a second). The same order: these drops are the
game's own limits, not caused by keeping the player's shots.

## Logs

- Dev build: `sound: <n> sounds not played in the last second, their AEMS modules full` (`0xBC98D`).
- `XBE_SOUND_LOG=1`, any build: the SDK's DirectSound logs each non-looping buffer cut short by the title (`dsound:
  cut by <how> from <caller>`, `sdk/LOCAL_CHANGES.md`), and `[[hook]]` `0xBEE70` each SNDstop of a sound still
  playing (`sound: stop from <caller>`, its voice, priority and age).
