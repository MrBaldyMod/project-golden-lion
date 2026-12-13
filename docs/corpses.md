# Bodies that stay

Killed soldiers, friend or foe, stay where they fell instead of fading away (`corpses` in settings.toml, PC Options
> Graphics > Bodies). Code: `src/common/corpses.cpp`, overrides in `src/game/hooks.cpp`, a `[[hook]]` in
`config/game.toml`. Addresses are the Xbox build's.

## How a soldier dies in the game

- Every soldier class's script ends the same way (`soldiera_roamer`, which the others build on, and the special classes
  such as `dday_beachgi`, `medic`, `wounded`, `cook2`, `jeep_driver`): after the death animation, `DisableCollision`,
  `FadeOut(t)` with t = 6-8 s at random (3 s in a few classes), a timer of t x 60 + 30 ticks, then `DestroyObject` on
  itself. A dropped weapon pickup (`CreateDumpObject`) is made when the animation ends and is its own object.
- Soldiers taken off by a level script (message 42 and others, state 73) skip the fade and are destroyed 3 s later.
  They do not become bodies.
- The death animations carry an opcode that raises script event 252: `DetachFromSoldier` for both hands with keep set,
  so the gun falls into the scene as a weapon node of its own (still in the soldier's weapon list).
- `FadeOut` is `0x67CD0` (thiscall on the soldier; the seconds), the built-in `0x258B0`. It sets `+0x46A0` (fading),
  `+0x46A4` (time, 0), `+0x46A8` (length), zeroes the velocity `+0x2340` and clears `+0x46B0` (weapons removed). The
  soldier's BeginUpdate (`0x66C50`) adds the frame's seconds to the time. The draw (`0x68B60`) fades the body and head
  from half the length (alpha override 128 x what is left, shadow too) and removes the weapons once at three quarters
  (`RemoveWeapons`, `0x661B0`).
- `DestroyObject` (`0x206C0`) calls `DelayDestroyObject` (`0x318D0`): the game object's scene node gets
  `MarkForDestruction(2)` (vtable slot 0; `0x56200` for animated objects) and the script's unique id becomes -1.
  `0x56200` queues the node's `Destroy` for 2 frames later (`0x71B60`, list `[0x1B9354]`, run by `0x71B10`), tells its
  observers (`0x72110`) and takes it out of the scene (`0x74440`, queued while the scene updates).
- The soldier's `Destroy` (`0x67D70`) calls its game object's: `BSGO_Soldier::Destroy` (`0x316F0`, vtable `0x12E864`)
  lowers the active soldier count `[0x185FC4]` (limit `[0x185FCC]`, checked before spawning), unlinks the record from
  the German list (`[0x1860EC]`; record `+8` next, `+0xC` previous), cleans up the soldier (`0x68330`), gives it back
  to the animated object pool (`0x57F60`), destroys the script object (`0x2EA30`; record `+4`) and frees the record
  (`0x2F3A0` on the allocator `0x186150`). The soldier is record `+0xE4`.

## The soldier object

- Vtable `0x136B98` (the only one: every soldier class uses it). Slots: 0 MarkForDestruction, 2 Destroy, 3
  BeginUpdate `0x66C50`, 4 UpdateAI `0x66D20`, 7 AttemptUpdate `0x66DF0`, 8 OnCollision, 9 CommitUpdate `0x66E40`,
  10 Draw `0x68B60`, 11/12 the local/world bounding volume by type, 18 IsVisible `0x55F90`, 19 IsDrawEnabled, 21
  SetCollisionId, 24 HandleBulletCollision `0x69100`, `+0x130` DetachObject (by attach point name).
- Volumes: `+0x22F0`/`+0x22F8` local/world box, used to cull (IsVisible transforms the local one by the matrix
  `+0x22B0` into the world one, then asks the world one); `+0x22F4`/`+0x22FC` the animated per-bone hit volumes
  (0x7C0 bytes each, a pool of 50). Inline spheres (CVolSphere, vtable `0x12DE98`, radius `+0xC`, centre `+0x10`):
  `+0x4610`/`+0x4630` (0.25 m; bounding volume 2, which nothing in the game asks for), `+0x4650`/`+0x4670` (1 m
  round 0.9 m up; volume 3). The shadow's draw (`0x498A0`) copies the owner's world volume 3 as a 0x50-byte box
  (`0x89ED0`) each draw, so volume 3 is left alone.
- Shadows: each soldier's shadow (`+0x46C0`, vtable `0x1305E4`; on byte `+0x60`, read by slot 2 `0x49860`) queues
  itself while drawn (`0x498A0`, slot 1, from the soldier's draw at `0x690EF`) in the shadow casters' list: the
  scene's `+0x68` (draw context `+0x104`; data `+0`, count `+8`, room `+0xC`), 20 entries (0x50 bytes) made by the
  scene's init (`0x73B70`). The append has no bound, and the world's shadows (`0x6FC00` -> `0x40D20`) draw the list.
  The console never has more than 20 soldiers in view. The local box is no fixed size: `CAnimObject::Draw` (`0x55B50`)
  ends with vtable `+0x128` (`0x58DD0`), which sets its extents from the pose (`0x8A030`, a CVolBox setter writing
  `+4..+0x4F`), so whatever `+0x22F0` points at must be a box. Boxes come from a pool of 450 (`0x186118`, 0x50
  bytes, a vtable and no pointers).
- `+0x2300` the script object; `+0x3750` the AI doodad (its `CleanUp`, `0x19490`, deletes the controller at `+4`
  without clearing it); `+0x4548` nine weapons; `+0x456C` eight attachments by attach point, their types at
  `+0x458C` (1 a static object such as the held gun); `+0x477C` the mounted gun's weapon every soldier gets.
- `CleanUp` (`0x68330`): frees the four volumes (`0x30010` animated, `0x30060` box; the pointers are not cleared),
  `RemoveWeapons` (detaches both hands, takes each weapon out of the scene if it is there and gives it back to the
  weapon factory `0x19A37C` with `0x99B60`), frees a static object attached at the head, then the doodad's CleanUp.

## Pools

- Animated objects (`0x19A398`): soldiers, players and the player's weapon models share one pool of 26 objects (52 in
  multiplayer) of 0x5000 bytes, made at each level load (`0x57F90`, from `0x44390`); free list `+8`, linked through
  object `+0x2C`; `+0x10` the object size. `AllocateObject` (`0x57A70`) returns 0 on an empty list; `0x57410` makes
  the free list again at the level's teardown (`0x44A50`). Nothing else reads the pool's fields.
- Weapons (`0x19A37C`): 150 of 0x330 bytes; free list `+0xC`, active list `+0x10`, linked through `+0x24`.
  `CreateWeapon` (`0x999D0`, by type) and `0x99AF0` (by CRC) never check for an empty list.
- The scene (`0x2FC188`) runs every node through BeginUpdate, ConstrainVelocity, UpdateAI, CommitAI, AttemptUpdate and
  CommitUpdate each frame and keeps each node's extents for the collision sweep (lists reserved for 500 entries); a
  node with collision id -1 is skipped by the sweep but still updated. `CScene::Draw` (`0x72B10`) draws each node with
  `IsDrawEnabled && IsVisible(context) -> Draw(context)`, then the world's shadows (`0x6FC00`); at `0x72BF9` the loop
  is done and the draw context is at `esp + 0x10`.
- Skinning caches: `0x190284` (skinned objects, the CAnimated draw `0x38A90`) and `0x18FAC8` (hierarchy objects,
  `0x37890`), set up by static initializers through `0x36050` (thiscall; 16 slots, 0x180 vertices, 0xC0 / 8 bone
  matrices). Fields: `+0` slots, `+4` vertices, `+8` bones, `+0xC` frame parity, `+0x10` keys (object, age),
  `+0x14/+0x18` vertices and `+0x1C/+0x20` matrices, one of each pair by the frame counter's parity (`[0x2FA32C]`).
  `0x36120` ages every slot once a frame; `0x36160` finds the object's slot (age back to 0) or takes an empty one or
  the oldest, and says it is new (skinned again). With every slot used this frame it takes slot 0: an object drawn
  earlier in the frame is then shown with another's matrices. Sixteen is enough for the console's soldiers; with
  bodies in view the player's arms and gun (drawn after the scene) were thrown about as the view turned.

## What the port does

- `FadeOut` is skipped while `corpses` is on (the velocity is still zeroed); the soldier is noted as dying.
- When a dying soldier is marked for destruction, the game takes it out of the scene as before, and the body goes on
  our list, drawn from the hook at `0x72BF9` (IsDrawEnabled, IsVisible and Draw through its own vtable, before the
  shadows so its shadow blob stays). A body is drawn without its shadow (the on byte cleared for its draw) when the
  shadow casters' list is full: bodies past it ran over the list's end into the next heap block (a scene collision
  sweep entry there, then a crash in the scene's sort `0x72D90`, at 55+ bodies in a big fight). The living are drawn
  before the bodies, so their shadows always have room.
- Its `BSGO_Soldier::Destroy` does all but the clean-up and the pool: the active count, the German list, the script
  and the record go as before. In place of the clean-up: the doodad's CleanUp done by hand (`0x19490` is reached
  only by CleanUp's tail jump, so it is no function of its own in the recompile: its controller's deleting
  destructor, vtable slot 0 with 1; the pointer then cleared), the four
  hit volumes freed, the two culling boxes copied into our own room (system region, two a slot) and the pool's
  given back (the pool's kept when our room is full; their pointers are cleared before `CleanUp`), the weapons not held
  and not dropped given back (the mounted gun's too); dropped guns are taken out of the scene and drawn with the body.
  So a body is no longer updated, has no collision, AI or script, and costs a cull test and a draw a frame.
- Room: `max_corpses` extra animated objects in the system region (read at launch, 64 x 20 KB by default) join the
  pool's free list after the game's own at each level load. Past `max_corpses`, the oldest body fades out as the game
  fades them (3 s, the second half visible; its guns go at three quarters), then its room goes back through the
  soldier's own `CleanUp` and `ReleaseObject`. One body fades while fewer than 16 weapons or 3 animated objects are
  free; below 4 or 1, the oldest goes at once, and an empty pool in `AllocateObject` or `CreateWeapon` frees one there.
- Both skinning caches get 64 slots (system region, about 2.4 MB and 0.8 MB), and bodies are drawn newest first only
  while each cache has more than 8 slots not used this frame, so the player's arms and gun always find one.
- Turned off in play, the bodies kept fade out; new deaths fade as on the console.
- At the level's teardown (`0x44A50`) the bodies are freed first, as their soldiers would have been; the list is also
  dropped at each pool set-up. Quick saves carry it.
- Not handled: a body on something that moves stays where it was when its script ended.
