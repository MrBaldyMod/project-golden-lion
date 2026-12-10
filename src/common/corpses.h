#pragma once
#include <cstdint>
#include <vector>

struct X86Context;
namespace snapshot {
class Writer;
class Reader;
}  // namespace snapshot

// Bodies that stay (docs/corpses.md). A killed soldier's script fades the body out (FadeOut, 6-8 s) and then destroys
// the soldier. With the corpses setting on, the body does not fade; when the script destroys the soldier, its AI,
// script, collision and hit volumes go as before, but the body (and the guns it holds or dropped) is kept out of the
// scene and drawn on its own: no updates, no collision, only a draw a frame when in view. Helmets knocked off are the
// game's own thrown objects and go as before.
namespace corpses {

// settings.toml: corpses (PC Options > Display, "Bodies") and max_corpses (settings.toml only, read at launch: the
// pool room made for them). Past max_corpses, or when the game's soldier or weapon pools run low, the oldest body
// fades out as the game's do. Off, new bodies fade as on the console and those kept fade out.
extern bool g_enabled;
extern uint32_t g_max;
constexpr uint32_t kMaxDefault = 64, kMaxLowest = 8, kMaxHighest = 256;

// a soldier's FadeOut (0x67CD0, thiscall; the seconds): true when it is taken over (no fade)
bool FadeOut(uint32_t soldier);
// a scene node is marked for destruction (0x56200): before the call, whether it is a dying soldier; after, the body
// is drawn from the corpse list
bool Dying(uint32_t node);
void Marked(uint32_t soldier);
// BSGO_Soldier::Destroy (0x316F0, thiscall on the script's game object): true when the soldier became a corpse (the
// rest of the destroy done here, the soldier itself kept)
bool Destroy(X86Context& ctx, uint32_t bsgo);
// a skinning cache's init (0x36050, thiscall; slots, vertices, bones; static init): the two the game draws animated
// objects through get 64 slots, not 16. False for any other (the game's own init runs)
bool SkinCacheInit(X86Context& ctx);
// the scene's draw (hook at 0x72BF9, after its nodes, before the shadows): the corpses in view
void Draw(X86Context& ctx, uint32_t draw_context);
// after each gameplay frame (0xA8230): fades and frees bodies past the limits
void Frame(X86Context& ctx);
// a soldier or weapon is about to be taken from its pool (0x57A70, 0x999D0, 0x99AF0): an empty pool gets the oldest
// corpse's room back at once
void NeedObject(X86Context& ctx);
void NeedWeapon(X86Context& ctx);
// the animated object pool was set up (0x57F90, each level load) or its free list made again (0x57410): our extra
// room joins it
void PoolReady();
// the level's teardown begins (0x44A50): the bodies are freed before it, as their soldiers would have been
void LevelEnd(X86Context& ctx);
uint32_t Count();

#if MOHF_DEV
// the weapons bodies keep, for the dev build's scene check
struct DevGun {
    uint32_t soldier, weapon;
    bool held;
};
void DevGuns(std::vector<DevGun>& out);
#endif

void SaveState(snapshot::Writer& w);
void RestoreState(snapshot::Reader& r);

}  // namespace corpses
