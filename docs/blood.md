# Decals and blood effects (M11)

Researched 2026-12-07, approved for the plan, not started. Addresses are Xbox virtual addresses in `DEFAULT.XBE`,
checked with `tools/disasm.py`. Names and logic come from the GameCube decomp (reference only, nothing copied).

## The game's decals

- One global manager, `CBulletDecalManager`, at `0x19A3E8`.
  - 13 decal types ("bins") of 0x80 bytes from `+0x40`, each with one texture.
  - List pointer at `+0x6C0`, count of decals placed at `+0x6C4`.
  - The level's `decal.crp` resource at `+0x6C8`: per type, a shape-file name, width, height, a min/max scale
    and a rotation range.
- A decal is 0x68 bytes: 4 vertices of 24 bytes (position, colour, UV), the next decal in its bin at `+0x60`,
  the bin at `+0x64`.
- It's one flat quad, built from a collision contact:
  - placed on the surface normal, with a random spin and a random scale;
  - raised 0.005 off the surface;
  - drawn alpha-blended with a depth test and no depth write.
- The type comes from the surface material (`GetDecalIndex` `0xA99D0`; -1 means no decal).
- Only bullet hits on level geometry make decals. `AddBulletDecal(collision, bool)` is at `0x45500` (thiscall), and
  its only caller is the world hit handler at `0x6FA7F`. `InitBulletDecalFromCollision` is at `0x44E50`.
- `Init` `0x453D0` points the list at a static array at `0x19AAC0` (512 entries). It calls `0x45340`, which writes
  each decal's UVs and white colour up to the end address `0x1A7AD4`. Nothing else uses the array's address.
- Slots: helper `0x44DF0` (`cmp 0x200`, `and 0x1FF`). Past 512 it reuses the oldest decal and unlinks it from its
  bin through `0x44CD0`. `Reset` `0x44DB0` clears the count and the bins.
- Drawing: the bin's `Link` at `0x45260` sets its states, then calls `DrawVerticesUP(QUADLIST, 4, decal, 24)`
  **once per decal, every frame**. Decals are never culled.

## Raising the decal limit (do this first)

- **Draw cost.** Each `DrawVerticesUP` goes through the SDK (`sdk/runtime/xdk/d3d8.cpp`, `D3DDevice_DrawVerticesUP`):
  - the device lock;
  - a push-buffer walk;
  - a copy into the 4 MB UP ring;
  - one backend draw.

  Once the decals fill up, that's 512 draws a frame; 4096 decals would be 4096. Fix it by overriding `0x45260`:
  copy each bin's decals into one buffer and draw them with a single `DrawVerticesUP(QUADLIST, 4 × count, …)` and
  the same states. That's at most 13 draws a frame, and it's how the GameCube version draws them.
- **Limit.**
  - Override `0x45340`: on first use, allocate N × 0x68 bytes with `mem::AllocSystem`, point `+0x6C0` at it, and
    initialise N entries the same way.
  - Override `0x44DF0` with N in place of 512.
  - Add a setting, `[graphics] max_decals`, default 512.
- **Memory.**
  - The system region (`0xB0000000`, 256 MB) is separate from the game's 64 MB. 4096 decals are 416 KB,
    allocated once and kept across levels.
  - The per-frame upload is about 96 bytes a decal (about 400 KB at 4096), well inside the UP ring's 2 MB half.
  - Unlinking the oldest decal walks its bin's list, which takes microseconds.
- **Measure.** With `XBE_HITCH=1`, shoot walls past 512 decals. Compare frame times before batching, after
  batching, and with a larger limit.

## Blood

The game's own blood puff (particle system `0x6DA45FE8`) is too small to notice in play, so the visuals will be our
own. The game's hit data and its world line test are used as they are.

**Hit data.** The soldier's bullet hit handler (around `0x69400`; GC `CSoldierObject::HandleBulletCollision`) has:
- the bullet's forward direction;
- the contact point and normal on the body;
- the body part: 0/1 head, 2 and 9-12 torso, the rest limbs (head damage ×3, limbs ×0.5);
- the damage, the shooter and the side that was hit.

It spawns the blood puff with `push 0x6DA45FE8; call 0x494B0` at `0x6940A`. `0x494B0` is
`CParticleSystem::Create(id)`, and `PlayImpactSound` is at `0x80340`. A `[[hook]]` there gets everything needed.
Another blood spawn at `0x58657` is probably the animated player's hit handler.

**World line test.** The AI's line of sight (GC `CAIFilterGlobal::CheckVisionLineToEnvironment`) builds a line,
takes the world object's bounding volume and calls `TestCollision(line, collision)`. The contact it fills
(position, normal, surface) is what decals are built from.
- **Wall splat:** cast from the body contact along the bullet's direction for about 2 m, with a small cone
  jitter. A splat appears only where that path meets a wall, so a shot from the front marks the wall behind and a
  shot that couldn't reach a wall marks nothing. Keep only wall-like normals.
- **Ground splat:** cast down from a random point within a small radius of the hit. Keep only up-facing normals.
- Skip surfaces whose decal index is -1.
- Static props (crates, sandbags) aren't in the world volume. The AI's `MechanicCollisionChecker` pass would add
  them later.

**Irregular shapes.**
- Splat shapes come from the texture's alpha, so any PNG works.
- Uneven surfaces need a check: the quad is flat and isn't clipped. Before placing it, cast 4 short rays at the
  corners; if they aren't on one plane, shrink the quad or skip it.
- Clipping against the nearby collision triangles would be possible later.

**Fatal head shot.**
- Health and death are in the soldier's script. The handler only sends script event 43 with the scaled damage.
- Remember the last hit per soldier (part, point, time), then find where the death becomes visible:
  - The lead is the script built-in `UpdatePlayerStats` (stat 3 = enemies killed), where the current script object
    should be the dying soldier.
  - The fallback is the death animation state.
  - Both need Xbox RE.
- Cloud: either spawn a blood system several times with jitter, or build one. `CParticleSystem::Create(void*)`
  takes a whole particle definition, so a copy can be made bigger, longer-lived and tinted. No art is needed.

**Rendering.**
- The game's 13 bins are fixed in the manager's layout, so blood gets its own list: about 128 decals, cleared
  from the `Reset` override, drawn right after the game's decals with the same states, one batched draw per
  texture.
- Textures are PNGs in a resource folder (proposed: `assets\blood\ground\`, `assets\blood\wall\`). Loading them
  shares work with the planned PNG textures for the PC page.

## Steps (one at a time, each confirmed in play)

1. Batch the decal draws (`0x45260`), then make the limit a setting. Measure with the hitch recorder.
2. Hook the soldier hit (`0x6940A`) and log the part, point and direction.
3. Wall line test along the bullet path, placing a test decal of an existing type through `AddBulletDecal`.
4. Ground line test within a radius.
5. Our own blood list with PNG textures; `[blood] enabled`, max decals.
6. Corner check (4 rays): shrink or skip.
7. Fatal head shot detection and the blood cloud.
