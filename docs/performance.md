# Performance

Measured with `XBE_PERF=1` (dev build): a `perf:` summary line a second in `logs\mohf.log` and F6 profiles
(`logs\profile_<time>.txt`), see `sdk/LOCAL_CHANGES.md`. Measure with `fps_cap = 0` and `vsync = false`.

## How a frame is made

The game's thread runs the update and the draw walk; each Direct3D draw is recorded (state changes since the last
draw) for the render thread, which turns it into D3D12 calls while the game records the next frame. After its
present the game waits for the render thread's previous frame and for the GPU's previous frame. The slowest of game
thread, render thread and GPU sets the frame rate.

## D-Day, landing boat (2026-12-11, first measurement)

| View | fps | draws | game thread | render thread | GPU |
|---|---|---|---|---|---|
| beach | ~127 | ~5100 | 7.9 ms (update ~2, recording 2.6, rest waits) | 7.9 ms busy, 0 idle | ~2.6 ms |
| away | 330-640 | 650-850 | 1.6-3.0 ms | 1.6-2.0 ms | 0.8-1.9 ms |

CPU bound on draws, not the GPU. The beach is about 5000 small draws (~47 vertices each): the world mesh pieces'
walk `0x411B0` sets each piece's light constants (`SetVertexShaderConstant1`), its vertex buffer and draws it
(`DrawIndexedVertices`). The game's own update (`0xA8230`) is about 6% of the game thread.

Render thread costs per beach frame (profile): hashing 19% (`gpu::Hash`), texture change checks (`MemSig`, ~530
textures, 6.5 MB hashed a frame) 9%, palettes 6%, vertex assembly 6%, compares and copies (`memcmp`/`memmove`) ~15%,
driver ~15%, the perf instrumentation itself ~8%.

## Changes

1. Vertex constants: the game thread compared all 3 KB on every draw, the render thread compared and copied them
   again. Now marked per 4 registers where they are written, compared by a change count on the render thread.
2. Palettes read and hashed once a frame per palette instead of per draw and stage.

### Second measurement (after changes 1-2)

Boat, beach: ~127 -> ~140 fps (7.9 -> 7.15 ms); recording on the game thread 2.6 -> 2.05 ms. Landed, by the
beached landing craft facing the bunkers: ~177 fps, ~4100 draws, render thread 5.6 ms, GPU ~2.4 ms.

Render thread with names (boat, beach): texture view and sampler setup 19% (vertex texcoord scan for wrap-as-clamp
4.5%), texture binding 18% (texture change hashing 8.6%), geometry upload 13%, constants 11% (`DrawConstants`, 2 KB,
compared each draw: 4.5%), render target CPU-write check 7% (a mutex each draw: 3%), vertex assembly 7%, the perf
instrumentation 5%. Game thread: waiting for the GPU's previous frame 41% (a result of the render thread being
late), `Threaded::Draw` 29% of which `SendState` 22% and header lookups 11%; the game's update 8%.

3. Render target CPU-write check without the lock while nothing was marked since its last check.
4. Texture change signatures hashed in four independent chains.
5. View and sampler sets of the previous draw reused when byte-equal.
6. Header lookup cache 64 -> 4096 entries (the beach's vertex buffers all missed 64).

Not done, candidates: `DrawConstants` compare (2 KB a draw), vertex constants upload (3 KB a draw; only the
registers a program reads would do), vertex data upload (~11 MB a frame), allowing two GPU frames in flight (the
game thread waits for the GPU's previous frame after each present).

### Third measurement (after changes 3-6), render resolution 150% throughout

Boat, beach: ~150 fps (6.6 ms, render thread the limit); landed spot: ~192 fps. No visible difference reported.
Texture signature hashing is now bound by memory (6.3 MB read a frame). Game thread recording stayed at 2.0 ms:
`SendState` still compares ~3 KB a draw (render and texture stage states are re-read from the title's memory each
draw, `SyncDeferred`, so they cannot be marked dirty), `Header` is cache misses on ~5000 scattered vertex buffer
headers, not lookup misses.

7. Programmable draws' `DrawConstants` compared without the fixed function block.
8. Per-draw timers only with `XBE_PERF=2`.

### Fourth measurement (after changes 7-8)

Boat, beach: ~161 fps (6.2 ms); landed spot: ~213 fps (4.7 ms). No visible difference. Render thread: texture views
and samplers 19% (texcoord scan 6.8%), texture binding 16% (texture signatures 7.4%, memory bound), geometry upload
15%, constants 11%, vertex assembly 8%, driver about 20%. Game thread: about 35-40% waiting for the GPU's previous
frame (the render thread late), `Threaded::Draw` 33% (`SendState` 24%), the game's own work about 4 ms a frame.

9. Game thread state marked dirty by group (`g_state_dirty`: render and texture stage states, pixel shader
   constants and viewport, scissors, transforms, lights and material and the rest); `SendState` compares only the
   marked groups. `SyncDeferred` now compares the title's deferred render and texture stage states with the last
   copy and marks them only on a change. `XBE_STATE_CHECK=1` still compares the unmarked groups and logs a change
   found there (a write that was not marked).
10. A prep thread between the game thread and the render thread (`XBE_PREP=0` turns it off). For each draw it does
    the vertex assembly, the texcoord range scan and the texture signatures ahead, from its own copy of the state;
    the render thread takes them when no guest memory was written since (read-backs, late copies, CPU surface
    copies and a quick load count writes, `g_guest_writes`), else it makes them itself. The summary line shows the
    prep thread's busy time and the share of draws taken prepared and made again.

### Fifth measurement (after changes 9-10)

| Run | boat, beach | landed spot |
|---|---|---|
| prep thread on | ~195 fps (min 184), render thread 5.1 ms busy, prep 1.7 ms | ~264 fps (min 224) |
| `XBE_PREP=0` | ~165 fps (min 158), render thread 6.1 ms | ~218 fps (min 180) |

`XBE_STATE_CHECK=1` logged no unmarked state change. Recording on the game thread 2.0 -> 1.6 ms. No prepared draw
was made again (0%). The render thread is still the limit at the beach: vertex and index upload (`DrawGeometry`,
copies 6%) 21%, texture views and samplers 15%, constants 11%, texture binding 10%, target binding 4%, the driver
about 25%, the perf timers (`XBE_PERF=1` only) about 3.5%. The prep thread is about a third busy. Game thread: 27%
waiting for the GPU's previous frame, `Header` 15% (cache misses reading ~5000 vertex buffer headers).

11. The prep thread also describes each stage's texture (`Describe`, `TotalSize`) and the target surfaces' sizes;
    the render thread takes them by header (a header copy never changes).
12. D3D12 reuses the last draw's pixel key hash and pipeline when the key bytes are equal, and the last render
    target lookup when the surfaces, depth use and extension keys are equal in the same frame and no target was made
    or released since (`targets_gen_`).
13. Palettes: the last one looked up is kept in front of the map.
14. Game thread `Header`: a hit compares with the direct-mapped table's own copy, not the map node's.
15. Profiles list samples by source line too (the executable's innermost frame).

### Sixth measurement (after changes 11-15)

Boat, beach: ~212 fps (min 202), render thread 4.7 ms; landed spot: ~277 fps. No visible difference. By line: vertex
and index copies to upload memory ~10%, texture view sets 8.5%, `DepthCopy`'s two target lookups every draw 4.6%,
the first read of each prepared draw (another core's cache) ~4%, samplers 4.8%. Game thread ~3.8 ms of work
(`Header` still ~18%: reading the title's vertex buffer headers misses the cache), 19% waiting.

16. The prep thread copies each draw's vertices and indices into an upload ring of its own (`PrepRing`, 128 MB,
    D3D12's); the render thread reports at each submit how far the draws it took reach and the fence value, and the
    ring reuses memory once the GPU is past it. A full ring leaves the copy to the render thread.
17. `DepthCopy` remembers the last check that found nothing to copy (same target surface, stage 0 texture header,
    no target made or released since).
18. The render thread prefetches the next draw's prepared data.

### Seventh measurement (after changes 16-18)

Boat, beach: ~256 fps (most seconds 244-260), render thread ~4.0 ms; landed spot: ~322 fps, dips to 211-231 with
the render thread idle part of the frame: the game thread is the limit there. No visible difference. Game thread
(landed): the game's own code ~38%, recording ~40% (`Header` 19%: its table entry and map misses, and the read of
the title's header). The dev build's scene check (`dev::SceneCheck`, dev only) is ~4% of it.

19. The game thread reads the clock for the recording timers only with `XBE_PERF` (two clock reads a draw before).
20. Header and use tables: 8192 slots by a multiplicative hash of the address (low address bits collided).

### Eighth measurement (after changes 19-20)

Boat, beach: ~252 fps; landed: ~305 fps (where the camera looks moves this); dips to 204-226 fps around one spot
later in the run, with the render thread idle 1-1.5 ms a frame: the game thread, whose own code (the game's update
and its draw walk) took 3.0-3.5 ms there against 2.3 ms on the boat. `Header` still ~16% of the game thread
(changes 19-20 are not visible with `XBE_PERF` on: the clock is read then anyway).

21. Each state slot (stage textures and palettes, streams, target, depth) keeps its own copy of the last header it
    named; a draw naming the same unchanged header skips the table.

### Ninth measurement (after change 21)

Boat, beach: ~252 fps (lowest second 239, render thread ~4.0 ms); landed: ~308 fps (lowest 251), including looking
between the bunkers and the water during the fighting. 1 of 211 gameplay seconds under 240 (239.3), with the
`XBE_PERF` instrumentation on. Recording on the game thread 1.6 -> 1.4 ms (beach), 1.2 -> 1.0 ms (landed); `Threaded::Draw`
39% -> 29% of the game thread. The earlier 204-226 dips did not come back.

In play without `XBE_PERF` (dev build, the in-game counter): landing craft facing the beach ~290-310 fps; by the
bunkers facing the water during the fighting ~270-290, rarely 250. Goal (240 throughout D-Day) met.

## Review (2026-12-11)

Every change gives the same frame as before: the memos are taken only on byte-equal inputs, with counters for
anything that frees or reuses what they point at (`views_gen_`, `smp_gen_`, `targets_gen_`, the frame); the prep
thread's work is used only while `g_guest_writes` is unchanged, and the state groups were checked with
`XBE_STATE_CHECK=1`. Palettes, read once a frame since change 2, are read again within a frame after a lock of the
palette (the texture is re-uploaded on a palette change, as before). Memory: the prep upload ring is a fixed 128 MB
upload buffer, freed with the renderer; a recycled batch drops a prepared draw's buffers over 256 KB; the prep
thread's signature memo is emptied every frame.
