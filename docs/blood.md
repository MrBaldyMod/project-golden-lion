# Decals, blood splats and the blood cloud

How the game's bullet decals, world line tests, surface materials and particle effects work, and how the port's
blood splats and head shot blood cloud are built on them. Addresses are Xbox virtual addresses in `DEFAULT.XBE`
(NTSC), checked with `tools/disasm.py`. Class and function names come from the GameCube decompilation, used as a
reference for names and structure only. Each finding is marked **confirmed** (seen working in play) or
**unconfirmed** (read from the code, not yet seen in play).

The code is in `src/common/decals.cpp` (the game's decals), `src/common/blood.cpp` (hits, line tests, splats) and
`src/common/blood_cloud.cpp` (the cloud), with the overrides in `src/game/hooks.cpp`.

## The game's bullet decals

- One global manager, `CBulletDecalManager`, at `0x19A3E8`.
  - 13 decal types ("bins") of 0x80 bytes from `+0x40`, one texture each.
  - Decal array pointer at `+0x6C0`, count placed at `+0x6C4`.
  - The level's `decal.crp` at `+0x6C8`: per type, a shape-file name, width, height, a min/max scale and a rotation
    range.
- A decal is 0x68 bytes: 4 vertices of 24 bytes (position, colour, UV), the next decal in its bin at `+0x60`, the
  bin at `+0x64`. It is one flat quad on the surface normal, raised 0.005 off the surface, with a random scale and a
  random turn within the type's rotation range. It is drawn alpha-blended, with a depth test and no depth write.
- Only bullet hits on level geometry make decals. `AddBulletDecal(collision, bool)` `0x45500` (thiscall) is called
  only from the world's bullet hit handler (`0x6FA7F`). `InitBulletDecalFromCollision` is `0x44E50`.
- `Init` `0x453D0` (once, at startup) points the array at a static block at `0x19AAC0` (512 entries) and calls
  `0x45340`, which writes each decal's UVs and white colour. `Reset` `0x44DB0` (each level) clears the count and the
  bins. The destructor `0x44D10` destroys the 13 bins by index only.
- Slots come from `0x44DF0`: past 512 the oldest decal is reused and unlinked from its bin (`0x44CD0`).
- Drawing: a bin's `Link` (`0x45260`, vtable `0x12FF98` +0xC; `HasDecals` `0x452F0` at +0x10) sets its states and
  calls `DrawVerticesUP(QUADLIST, 4, decal, 24)` once per decal, every frame. Decals are never culled.
- Rotation (**confirmed** in the level data): in the levels checked every type is 0.1 x 0.1 m, scale 0.5-1.6, turn
  ±0.1-0.2 radians, except one type with a full turn. `0x54450` takes radians. Bullet holes barely turn by design.

**Port changes (confirmed).** The `0x45260` override draws each bin as one quad list (at most 13 draws a frame);
uncapped with 512+ decals a frame took 1.68 ms against 2.17 ms for the original loop. `MOHF_DECALS_UNBATCHED=1` runs
the game's loop. The `0x45340` and `0x44DF0` overrides make the limit the `max_decals` setting (128-16384, default
512; PC Options > Graphics offers 512-4096), in the system region. The manager's Reset (`0x44DB0`, each level start)
empties every bin and zeroes the count, so a changed limit takes effect there: the array is made anew (confirmed).

## Render order

- Render bins are kept in a render list, sorted by a priority at bin `+0x18`: `0x71850` (thiscall on the list, the
  bin) inserts a bin before the first one with a higher priority. `0x71A90` draws a list: `0x71960` walks the root
  bins (list `+0x18` the first, bin `+8` the next) and `0x71920` draws each bin (its `+0x10` "has anything", then its
  `+0xC` Link) and then its children (`+0xC` the first child, `+8` the next).
- The manager's own node draw (`0x45300`) sets the bins' shared states: `SetVertexShader(0x142)` and an identity
  world transform. The walk runs it only while its `+0x10` says the manager holds a game decal, but walks the
  children either way. Blood bins drawn in a level with no bullet hole yet used the previous draw's vertex shader
  (`B0471BD1` in an F3 capture, `0x142` once a hole was made) and the splats didn't show. The `0x45260` override now
  calls `0x45300` before each blood bin.
- The decal manager's bin is manager `+0x24` (`0x19A40C`), priority 5, in the list at `[0x1A7AC0]`
  (registered at `0x454ED`). Its children start at manager `+0x30`.
- Bin classes set their priority in their constructors (the base sets 2, then the class its own). GameCube values
  for comparison: sky 1, deforming meshes 3 and 8, the level's translucent bin 5, decals 6, particles 7, sprites 10,
  HUD/fader 113-114. The Xbox values differ (decals are 5).
- **Fading bodies hide decals (confirmed in a frame capture).** A soldier's body fading out hides the splat under it
  until it is fully gone. Fading bodies are drawn with an alpha override (GC `CSoldierObject::Draw`: animated mesh
  flag `0x100` and an alpha of 128 x the remaining fade). In the capture the fading soldier's draws are alpha-blended
  **with depth writes on** (skinned vertex shaders), and they come before the decal draws. So the part of a decal
  behind the body fails the depth test. The game's own bullet holes are affected the same way. Draw order in that
  frame: level geometry, soldiers (opaque, then fading), the level's translucent surfaces, particles, decals, then
  the first-person weapon after a depth clear.
- The render list `[0x1A7AC0]` in play (confirmed, dev log): priority 0 the sky (6 bins), 1 the level's opaque
  geometry (`0x191FB0`), 2 the soldiers (`0x2EA8A0`, `0x2F4F38`), 3 the level's see-through surfaces (`0x192110`), 4
  shadow blobs (`0x191F4C`, drawn as darkening), 5 decals (`0x19A40C`), 6 more skinned and particle bins (`0x2EA900`,
  `0x1B4C40`, ...), then sprites and HUD bins (9-110, some made at run time).
- **Port change (confirmed: splats show through fading bodies):** `decals::DrawEarly` (after the manager's Init and each Reset) moves the decal bin
  to priority 1, right after the level's opaque geometry. Bodies (fading or not), see-through surfaces and shadows
  are then drawn over the decals.

## The soldier's bullet hit (confirmed)

- The handler is `0x69100` (soldier vtable +0x60, thiscall on the soldier; the bullet, the collision). GC
  `CSoldierObject::HandleBulletCollision`.
- Collision `+0x18` is the contact: `+0` the body's outward normal (it faces against the bullet), `+0x10` the point,
  `+0x24` the body part.
- Body parts: 0/1 head, 2 and 9-12 torso, the rest limbs (3/4 arms, 13 foot, 14/15/17 legs seen). Damage is scaled
  by part, whole numbers: head ×3, torso ×1, limbs ×0.5. On a head hit the helmet can stop the bullet (the
  soldier's helmet chance, default 40%); then the head damage is ×0.75 (from the soldier's definition, default 75%),
  so 18 becomes 13. Matches the GC code and the logged damage.
- The bullet's virtual `+0x40` writes its forward vector.
- The hit goes to the soldier's script (the script object at soldier `+0x2300`) as event 43 through `0x2E850`, with
  a record of 0x18 bytes: `+0` shooter, `+4` damage (whole, after scaling), `+8` side hit (0 front; 1 or 2 from
  behind), `+0xC` bullet kind, `+0x10` part, `+0x14` burst count.
- Health and death are kept by the script; nothing in the hit says it killed. In play every kill was by the last hit.

### Damage and health

- A bullet's damage is a flat value per bullet type, with no falloff over distance (projectile record `+0x30`, read
  by `GetDamage`). The values come from `weapbul_easy/medium/hard.dat` (`weapbul_mp.dat` for multiplayer) in each
  level's `level.viv`, chosen by difficulty when the level loads. The files are the same in every level. Layout
  (little-endian on the Xbox): `+0` weapon count, `+4` projectile count, `+8` thrown count, then records, each a
  short type followed by a short index: type 1 is a weapon (80 bytes: `+0xC` bullet type, `+0xE` projectile flag,
  `+0x10` bullets a shot, `+0x14` mesh name); type 2 is a projectile (64 bytes, damage at `+0x30`); type 3 is
  thrown (76 bytes, damage at `+0x40`, radius at `+0x44`).
- Player weapons, damage a bullet on easy / medium / hard (the player's guns get weaker as the difficulty rises; most
  enemy guns get stronger):

  | Weapon | Easy | Medium | Hard |
  |---|---|---|---|
  | Colt .45, silenced pistol | 10 | 9 | 8 |
  | Walther P38 | 9 | 8 | 7 |
  | M1 Garand (shares the enemy record) | 9 | 8 | 7 |
  | Kar98 | 12 | 11 | 10 |
  | Springfield, Gewehr sniper | 16 | 14 | 12 |
  | Thompson, MP40 | 6 | 5 | 4 |
  | StG44, BAR, MG42 | 10 | 9 | 8 |
  | Grenades, Panzerschreck | 50 | 50 | 50 |
  | Panzerfaust | 30 | 30 | 30 |

- Enemy health is a byte per soldier in the level's `*_P.bpd` (soldier record, type 3, `+0x70`; trigger records
  inline from header `+0x28`, count at `+0x2C`, each record's size at `+4`). Difficulty does not change it when the
  soldier is created. Across all levels: mostly 8-20 (10 is the most common, then 20, 12, 16, 18 and 8), a few
  24-64, and a handful of 75-255 (scripted or boss soldiers).
- So a head shot does not always kill. A Thompson or MP40 head shot does 12 on hard (9 if the helmet stops it), or
  18 (13) on easy, which leaves soldiers with 16-24 health alive. Seen in play on easy: a soldier took 6 (torso),
  then 13 (head, helmet), and was hit again 25 s later. Whether the soldier scripts also scale the damage by
  difficulty has not been checked.
- World units are metres, z up.
- The game's blood puff: `push 0x6DA45FE8; call 0x494B0` at `0x6940A`, placed with the contact normal as its up axis.
  It lives 0.1 s and gives off about one particle, so it is hard to notice. `PlayImpactSound` is `0x80340`. Another
  blood spawn at `0x58657` is probably the player's own hit handler (unconfirmed).

## The world line test

How the player controller tests a line against the level (`0x61BDF`), and what the port uses for splats:

- The world node `[0x2FC1A0]`; its virtual `+0x30` (argument 0) gives the world volume (world `+0x150`, vtable
  `0x138858`). The world object's vtable is `0x1373E8`.
- A `CLine3` (0x40 bytes: start, end, end - start, length, length squared, two flag bytes at `+0x38/+0x39`) is
  wrapped as a fiber volume by `0x918C0` (thiscall on 0x50 bytes, vtable `0x138730`).
- A `CCollision` (0x20 bytes) is built by `0x90050`: `+0x8` time -1, `+0xC` scale 1, `+0x10` flags, `+0x14` result,
  `+0x18` the first contact, `+0x1C` the count. `0x900F0` gives the contacts back to their pool; `0x90280` is the
  copy (contacts included).
- MSVC laid out the volume's `TestCollision` overloads in reverse order: `+0x24` is `TestCollision(CVolFiber&,
  CCollision&, bool asked)`, `+0x38` the double-dispatch `TestCollision(IVolume&, ...)`.
- `0x3E330(bool)` sets the byte `0x143E08` (GC `CCDBObject::DisablePassThru`), which the player sets around its own
  tests. It affects box/sphere tests against flagged triangles, not lines.
- Results: 1 no hit, 2 a touching contact, 3 a line that goes past a surface.
- **Contacts only when asked (confirmed).** The triangle line test (`0x3AEE0`..`0x3B1A6`) adds a contact only when
  its `asked` argument is true. Not asked, the test is yes/no (3 or 1) with no contacts. Asked, with the collision's
  line bit (`+0x10` bit 0) set, every hit is result 2 with one contact: the nearest triangle, its unit normal and
  the hit point. With that bit set, the world volume's sub-volume loop (`0x932B0`) keeps the nearest compartment's
  contact (by the scale at `+0xC`). Without it, it keeps the last compartment with the highest result.
- A contact (0x30 bytes): `+0` normal, `+0x10` point, `+0x20` depth, `+0x24` the triangle, `+0x28` the volume,
  `+0x2C` the next contact.
- A triangle's info word at `+0xC`: bits 0-10 the material (signed, -1 none), bits 11-21 a texture-swap index (signed;
  breakable surfaces such as windows switch textures and can stop colliding, see `0x6F6E0`).
- Static props (crates, sandbags) are not in the world volume, so splats don't land on them.

## Surface materials (confirmed)

- The table is `[[0x2FC2EC] + 0x34]`, 12 bytes per material, numbered per level:
  - `+0` flags: bit 0 shoot-through (`IsShootThru` `0xA9A30`);
  - `+2` decal type (int16; `GetDecalIndex` `0xA99D0`; -1 none);
  - `+4` impact sound (int16; `0xA9A10`);
  - `+8` impact effect, a particle record id (`GetParticleCRC` `0xA99F0`). The ids are the same in every level.
- The world's bullet hit handler `0x6F6E0` (GC `CWorldObject::HandleBulletCollision`, world vtable +0x60):
  - If the triangle's texture-swap index is set and that surface no longer collides, the bullet passes.
  - With a material: the impact effect (for projectile bullets, or any bullet on shoot-through surfaces), a decal
    when the bullet is a projectile and the decal type isn't -1, the impact sound and an AI noise; then, on a
    shoot-through surface, the bullet passes (`PassThrough`).
  - Without a material: a generic dust effect (`0xE9AC3F2E`) and impact sound 1, no decal.
- So a surface can show an impact effect but no bullet hole (decal type -1), and bullets pass through shoot-through
  surfaces without a hole.
- Invisible walls (for example the boatyard railings in Eye of the Storm) are shoot-through, with no sound or effect.
- Water is shoot-through too and has no flag of its own. It is known by its impact effect, the splash `22DE33EE`
  (flags `2B` in Eye of the Storm).

## Blood splats

**Hit hooks (confirmed).** The `0x69100` override brackets the game's handler (`blood::HitBegin`/`HitEnd`). The
`0x2E850` override hands event 43's record to `blood::ScriptEvent` during the hit.

**Textures (confirmed).** PNGs in `resources\blood\wall\` and `resources\blood\ground\` (up to 8 each; a kind with
none uses the other's), found beside the exe or up to 5 folders above it. They are loaded with WIC, scaled to powers
of two (at most 512), given a mip chain (each level a 2x2 box weighted by alpha, so clear pixels don't darken the
edges), compressed to DXT5 and placed after a texture header in the game's shape format in contiguous memory: `+0`
format `0x62` (DXT5; `0x4A8E0` maps the shape formats `0x60`/`0x61`/`0x62` to D3D DXT1/3/5, `0x7D` is 32-bit ARGB),
`+4/+6` width and height, `+0xC` flags (`0x2000` native layout, swizzled for ARGB, set by `0x4AD10` itself for DXT;
the mip count less one in bits 28-31), the pixels from `+0x10`. Contiguous memory is short in play: as 32-bit ARGB
(1365 KB a 512x512 texture) only 4 fit (Omaha, 2026-12-09); DXT5 takes 341 KB. Wall and ground textures are loaded
in turn so a shortfall leaves both kinds some.

**Bins (confirmed).** One bin per texture, each a copy of the game's last bin with its material (`+0x28`) rebuilt by
`0x4AD10` (thiscall on the material, the texture header). The copy's material must not own the original's texture
(its `+0x28` bit 0 is cleared first), or rebuilding frees it. The bins are linked as children of the decal manager's
bin and drawn by the same `0x45260` override. The splats are a ring of decal pieces in the system region. A splat is
one or more pieces in a row (at most 32). Exactly `blood_splats` splats are kept (16-512, default 128; PC Options >
Graphics offers 128, 256 and 512), the oldest going whole; the ring has room for that many of the largest (32
pieces of 0x68 bytes each: 416 KB for 128, 1.7 MB for 512). It is sized when blood is first on and again at a level
start if the setting changed (confirmed).

**Wall splats (confirmed).** A line from the body contact along the bullet's path (jittered within a 4° cone) for
4 m. The splat goes on the first surface the bullet would stop at: shoot-through surfaces are passed (the line goes
on 2 cm past each, up to 8). Water stops the line with no splat. The surface must be wall-like (normal |z| < 0.7)
and face the shot. Size 0.6 m x `blood_size_min`-`blood_size_max` (default 50-150%, picked evenly), random turn,
0.01 m off the wall.

**Ground splats (confirmed).** A random point within 0.5 m of a centre 0.3 m on along the bullet's horizontal path,
at the hit's height (pulled back short of any wall between), then a line 3 m down. Up-facing surfaces only (normal
z ≥ 0.7). Water gets none. Size 0.7 m x the same range.

**Cut to the surface (confirmed).** A splat is placed at full size and cut to the collision triangles of
the surface it hits, so it ends at the surface's edges. The contact's `+0x24` is the triangle (`CDBTri`) and `+0x28`
the volume hit, a compartment's `CCDBObject` (the game's bullet hit `0x6F6E0` compares it with each compartment's
bounding volume). On the Xbox its `+0x30` is its collision database (CDB; `CCDBObject::Init` `0x3EC70` reads it
there; the GC build has it at `+4`), in world space. The level's own `*_C.cdb` holds only the materials; the
compartments' databases are streamed in with them:
- CDB `+0x14` group count, `+0x18` leaf count, `+0x1C` branch count, `+0x24` triangles, `+0x28` groups, `+0x2C`
  leaves, `+0x30` branches (the first is the root), `+0x34` materials (the table `[[0x2FC2EC]+0x34]` reads).
- Branch (0x1C bytes): `+0` type (1 a branch, else a leaf), `+4` front, `+8` back, `+0xC` plane (normal, d).
- Leaf: `+4` its box (60 bytes), `+0x40` group count, `+0x44` group pointers.
- Group: the triangles of one plane: `+0` normal, `+0xC` d, `+0x10` count (negated while a line test has the group
  marked), `+0x14` triangle pointers.
- Triangle: three vertex pointers (x, y, z floats), `+0xC` the info word (material in the low 11 bits).

The tree is walked within the splat's radius as GC `CCDBObject::GetIntersectingTris` does. The groups kept lie on the
hit plane (normal within about 10°, plane within 0.03 m) and face the way the hit triangle's group faces; their
shoot-through triangles are dropped. Each triangle cuts the square (Sutherland-Hodgman, in the square's own
coordinates, so the UVs follow), and each cut polygon is drawn as a fan of quads (a last triangle repeats its last
corner), each corner on its triangle's plane. A square the surface covers whole is one quad. At most 32 quads a
splat. In play (one run, 133 splats): none skipped, 93 whole, the rest 2-12 pieces at 6-97% of the square; about
0.12 ms a hit for both splats, against about 0.5 ms with the overhang check.

**Overhang check (confirmed; now the fallback, not reached in that run).** Used when there is no contact triangle or the hit triangle isn't
found in the walk. The quad's 4 corners and 4 edge middles are each tested with a short line from 0.1 m in front of
its plane to 0.1 m behind. Each must meet a surface within 0.03 m of the plane. A failed try shrinks the splat to
70%; after 3 tries it is skipped. About 0.5 ms a hit. Shoot-through surfaces are passed here too, so an invisible
wall just in front of a real wall doesn't fail the check (confirmed).

**Surfaces (confirmed in Eye of the Storm).** Splats go on any surface except shoot-through and water, whether or
not the game would put a bullet hole there. No splats appeared on water or on the invisible railings.

**Settings (confirmed).** `blood` (on/off, PC Options > Graphics > Blood): off, the hit hooks return at once, nothing
is loaded, our bins aren't drawn (`blood::Hidden`) and their splats are cleared. Splats are drawn unlit, with a
white vertex colour: their look is the PNG's alone.

## Particle effects

- The particle system manager is `0x1B4C40`. The level's particle records are at `+0x44`, 0xF0 bytes each, the
  count at `+0x48`, the id at record `+0x48` (GC `MOH_particle_Struct`).
- Record fields (GC layout; the numbers seen in the blood puff match it):
  - `+0x70` fog flags; `+0x71`, `+0x75`, `+0x7A` colours (RGBA bytes); `+0x79` render type;
  - `+0x82`/`+0x84` emission rate and delay (int16);
  - `+0x88` the system's life (seconds), `+0x8C` seed;
  - `+0x90` start position and `+0x9C` its random range (x y z);
  - `+0xA8` velocity and `+0xB4` its random range; `+0xC0` acceleration;
  - `+0xCC`..`+0xDC` five size values (what each does exactly isn't known);
  - `+0xE0` each particle's life; `+0xE4`/`+0xE8` rotation and its rate; `+0xEC` the texture (shape file).
- The blood puff `6DA45FE8`: colours `6D6D6D` grey, emission 1, delay 1, life 0.1 s, particle life 1.44 s, no
  position range, velocity ±(0.07, 0.07, 0.33), no acceleration, sizes 0.10 0.33 0.12 0.32 6.6.
- `CParticleSystem::Create(id)` is `0x494B0` (cdecl) → `0x483F0` (thiscall on the manager). It finds the record,
  takes an instanced system from the pool (`+0x58` free, linked through object `+0x120`; `+0x54` used; `+0x60`
  count) and **jumps** to the constructor `0x480E0` (thiscall, the record). The system keeps the record at `+0xF0`
  and reads it while it lives. `0x480E0` is only reached by that jump, so it isn't a recompiled function and can't
  be called on its own (doing so trapped).
- `0x494C0` is `Create(void*)`: a property system from another pool (`+0x6C` free list), for whole records.
- A system's virtual `+0x84` is `SetLocalToWorld` (a matrix: right `+0`, front `+0x10`, up `+0x20`, position
  `+0x30`; `0x54100` builds an identity), as the world's hit handler places impact effects. Effects spray along the
  matrix's up axis.

## Blood cloud (confirmed)

- On head hits (parts 0 and 1) the cloud is built from a copy of a particle record (the blood puff by default) with
  scaled and replaced values. `Create(id)` is called with the manager's record table pointed at the copy alone for
  the call, then put back. The game's own puffs are made from the original record and don't change.
- Defaults (tuned in play): 3 systems within 0.05 m of the hit, pointing along the bullet's path, particle life
  ×0.5, velocity ×2, velocity range ×4, colour `610707`.
- `blood_cloud.toml` beside the exe overrides them in every build. It is written with the defaults (every setting
  explained) at the decal manager's Init if missing, and read again on the next hit whenever it changes. Its `[set]`
  table writes raw floats into the record copy by offset.
- Only fatal head shots (unconfirmed in play). Event 43 is queued (`BSObjectTriggerEvent` with immediate false), so
  the script takes the damage when its thread next runs, after the hit handler returns (in play: by the end of the
  next gameplay frame). The soldier's health is in its game object: script object `+0xC` is a `BSGO_Soldier` (vtable
  `0x12E864`), whose `GetScriptData` (`0x91A20`) returns `+0x10`, the health, first in the script's data; it stops at
  0. Script object `+0x10` is its unique id (-1 once destroyed).
- Health 0 is not death: on the U-boat a soldier's head shot took it from 12 to 0 and the soldier walked on. A kill is
  counted by the script built-in `UpdatePlayerStats` (`0x24EC0`; stat 0 shots fired `0x79810`, 1 hits `0x79830`,
  2 hits taken `0x79850`, 3 enemies killed `0x79870`, thiscall on the shell `0x2FA430`), with the current script
  object at `[0x17CEE0]`. `0x79870` is called from there only.
- So: each soldier's last hit is kept; when `0x79870` runs with that soldier's script current, or (failing a match)
  in the frame its health reaches 0, the hit killed, and after the gameplay frame (`0xA8230`) the cloud is made at
  its point if it was to the head. A later hit replaces an earlier one, so a head shot followed by a fatal body shot
  gives none.
