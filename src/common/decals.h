#pragma once
#include <cstdint>

struct X86Context;
namespace snapshot {
class Writer;
class Reader;
}  // namespace snapshot

// Bullet decals (docs/blood.md, M11). The game draws each decal with its own DrawVerticesUP every frame; the bin's draw
// (0x45260) is replaced by one draw per bin.
namespace decals {

// a bin's draw (thiscall, ecx = the bin; two arguments, the second handed to its texture set): the original's states,
// then all its decals in one quad list. False when MOHF_DECALS_UNBATCHED=1 asks for the game's own loop.
bool DrawBin(X86Context& ctx, uint32_t bin, uint32_t arg);

// the states the manager's own node sets for all its bins (0x45300: vertex format 0x142, world transform identity).
// The scene walk runs it only while the manager holds a game decal (its +0x10), so a bin of ours drawn with no bullet
// hole in the level took the last draw's vertex shader and was lost (blood splats missing until the first bullet hole).
void Setup(X86Context& ctx);

constexpr uint32_t kDefaultMax = 512, kMinMax = 128, kMaxMax = 16384;  // the game's own limit is 512
extern uint32_t g_max;  // max_decals in settings.toml (PC Options > Display), taken at each level start

// the decal array's setup (0x45340, from the manager's Init): a max_decals array of the system region, set up as the
// game sets up its own 512
void InitArray();
// the decals the array holds now (0 before the first level start), and max_decals within its limits
uint32_t Slots();
uint32_t Wanted();
// after the manager's Reset (0x44DB0, each level start): a changed max_decals takes effect, the array made anew
void Resize();
// the next decal slot (0x44DF0, thiscall on the manager): past max_decals the oldest is taken back from its bin
uint32_t NextSlot(X86Context& ctx, uint32_t manager);

// The decals' bin drawn right after the level's opaque geometry (priority 1) instead of after the soldiers, shadows and
// see-through surfaces (its own priority 5): a fading body is blended but writes depth, so decals drawn after it were
// hidden behind it. After the manager's Init and each Reset; nothing happens if it's already there.
void DrawEarly();

// quick save (src/common/quick_save.cpp): the host state that goes with guest memory, taken with it and put back after it
void SaveState(snapshot::Writer& w);
void RestoreState(snapshot::Reader& r);

}  // namespace decals
