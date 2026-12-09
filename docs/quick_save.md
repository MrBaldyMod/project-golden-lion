# Quick save and load

In a mission, F5 saves and F9 loads (`quick_save` / `quick_load` in `[controls]`, rebindable on PC Options >
Keybinds). A short message at the top of the picture reports the result. The keys do nothing in the front end, on
the pause screen, while the PC options page is up, on loading screens and in movies.

One slot, kept in memory and written in the background to `quicksave\MOHF.qsv` beside the executable. After a
restart, start or continue any mission and press F9: the first load reads the file and replaces the running mission.
Only the same build of the executable can load a file; otherwise F9 says the save is from another version.

Code: `src/common/quick_save.{h,cpp}` (keys, message, our hooks' state), the SDK's `app/snapshot.{h,cpp}` and
`core/snapshot.h` (the machine), the `0xA8230` override in `src/game/hooks.cpp` (where it happens).

## What a save holds

Not the game's own save or checkpoint, but a snapshot of the whole emulated machine. Guest memory holds the level
and everything in it: the player's position, view, health and ammo, the enemies left and their state, opened doors,
broken glass, pickups taken, the scripts with their timers and event queues, the HUD. Beside it, each part of the
runtime with state outside guest memory saves a part (`core/snapshot.h`):

| Part | What it holds |
|---|---|
| `mem::SaveMemory` | All 64 MB of physical memory, every committed virtual page, the allocators and page commit map |
| `kernel::SaveObjects` | The handle table, dispatcher objects by guest address with their signal and owner, files with their positions, armed timers, queued DPCs, where each other guest thread is parked |
| `dsound::SaveSound` | Every voice and stream with its queued packets and play position, the listener, completed packets' callbacks still due |
| `d3d::SaveDevice` | The device state, shaders, vertex program memory, push buffer position, the guest memory the device made for itself |
| `xapi::SavePads` | The controller handles the game opened |
| The game's (`snapshot::SetGameState`) | Our hooks' host state that goes with guest memory: the decal array and vertex buffer (`decals.cpp`), the blood splats' textures, bins, pool and ring, the last hits, the cloud's record (`blood.cpp`, `blood_cloud.cpp`) |

## Where it happens

Host call stacks cannot be saved (each guest thread runs on a host thread, with a host frame per guest call), so a
save and a load both happen at the entry of the gameplay frame `0xA8230` (the decomp's `GameLoop`). Its only caller
is the level loop inside the boot function `0xA8D70` (`0xA9103`), so the main thread's host call chain is the same
there every frame. Recompiled code keeps every guest register in `X86Context`, so the host frames below hold only
return addresses.

The pause screen runs inside the same frame; the keys are ignored there (paused byte `0x2FA3DC`) and while the PC
options page is up, so a key pressed to change a binding does not save or load.

## How a load works

`snapshot::Save` and `snapshot::Load` first stop the world: every other guest thread parks in a kernel wait, delay or
yield; host threads that run guest code (vertical blank, DPCs, the DirectSound callback pump) wait before their next
guest call; host timers do not fire; the renderer is drained. A save or load is refused if a thread does not park
within 2 seconds.

A load restores the main thread's registers, all guest memory, the allocators, objects, voices and device state, then
our hooks' state, and the frame runs again from its start. Every other guest thread gets its stack and registers back
too (see below). Left as they are: the threads' blocks (KPCR, ETHREAD), the render thread's header copies in
guest memory (`mem::KeepOnRestore`), and host-only caches (textures and surfaces are compared with their bytes again,
`gpu::MarkAllDirty`; every simple render state is sent again, `gpu::MarkAllSimple`).

A load waits, retrying each frame for up to 5 seconds, until every other guest thread is parked where it was at the
save: the same stack pointer and the same code addresses on its stack. Then its host frames are those of the save
(each guest call is a host call, and recompiled code keeps the guest registers in `X86Context`), so its stack and
registers are put back from the save as well: the thread goes on as the saved one did. The kernel call it is parked in
only sets its result and pops its arguments on return.

Leaving those stacks as they were crashed a load in another level: the worker `0xB2720` (thread `2C`, started through
`0xB1EF0`) reads its work object once from its argument and keeps it in `ebx` (`[ebx+0x14]` its queue). That object
is allocated where earlier loading left room, `0x83FFF860` in the save's run and `0x83ED1860` in a run started from
the mission list, so after the load it read the save's sound data at the new run's address. Kernel objects are matched by handle and guest address, or by the objects the
same thread waits on, and made again if missing (files reopened by disc entry or host path, never truncated).

Guest clocks (interrupt time, tick count, performance counter, `rdtsc`) run from `kernel::GuestClockNs`; a load sets
them back to the save's moment, and armed timers keep their remaining time.

Loading a file in a later run needs the same host call chain below the frame hook (a rebuilt executable changes it),
the same guest threads at the same stacks and thread blocks (blocks have fixed slots by thread id,
`mem::AllocThreadBlocks`), and the host's own guest memory in the same places. A refused load logs why in
`logs\mohf.log` (`snapshot:` lines).

## Timer events

The XDK's `timeSetEvent` runs its events on a thread of its own (`0xD8050`, thread `18` in a level), which keeps the
table of events on its stack (`[0x3F2A84]`: 0x3F events of 0x44 bytes; kernel timer `+0`, callback `+0x28`, argument
`+0x2C`, in use `+0x30`, flags `+0x31` with bit 0 periodic, id `+0x32`, due interrupt time `+0x34` (64-bit, 100 ns),
period `+0x3C` (64-bit, negative)). When a periodic event fires, the thread adds the period to its due time and sets the
timer for due - now. EA's sound mixer runs on such an event, topping up six looping 50 ms PCM buffers (16-bit mono,
2400 frames each).

While loads left other threads' stacks alone, the due times there were the load's moment's while the guest clocks went
back to the save's: after a load of a save 19 seconds old the mixer's next tick came 19 seconds late, the buffers
looping their last 50 ms meanwhile (distorted, buzzing sound). That was fixed first by moving each due time with the
clocks; with the stacks put back the table is the save's and matches the clocks without that.

## Our hooks and guest memory

Our hooks allocate guest memory of their own (`mem::AllocSystem` / `AllocContiguous`) and keep its addresses in host
variables. A load puts the allocators back as they were at the save: a block allocated after the save is free again
in the allocator. So those host variables are saved and restored with the machine (the game's part above): after a
load they name the blocks the save had, which the allocators hold and the memory put back fills. A block made after
the save is forgotten, and made again when next needed. Caches of committed regions (`blood.cpp` `Readable`) are
emptied. Settings (`blood`, `blood_splats`, `max_decals`...) are not part of a save.

The frame-rate remainders (`frame_rate.cpp`, by guest address) are not saved; a stale one is under a tick.

## Status

Confirmed in play: save and load within a level, sound after a load, a load from the file in a run started on another
level, repeated saves and loads. Not available from the front end: a load happens only at the gameplay frame's entry
(start any mission, then press F9).
