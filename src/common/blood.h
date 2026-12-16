#pragma once
#include <cstdint>

struct X86Context;
namespace snapshot {
class Writer;
class Reader;
}  // namespace snapshot

// Blood (docs/blood.md, M11): splats on the walls behind soldiers hit by bullets, drawn as a decal bin of our own with
// textures from resources\blood\wall\.
namespace blood {

// settings.toml: blood and blood_splats (PC Options > Display), blood_size_min/max. Off, the hit hooks return at
// once and nothing is loaded; turned off in play, the splats go.
extern bool g_enabled;
extern uint32_t g_splats_kept;   // splats kept before the oldest goes (PC Options > Display), taken when blood is
                                 // first on and at each level start
constexpr uint32_t kSplatsDefault = 128, kSplatsMin = 16, kSplatsMax = 512;
// blood_size_min / blood_size_max: each splat's width is the base (wall 0.6 m, ground 0.7 m) times a percentage picked
// evenly between them; for blood splats only, not the game's bullet holes
extern uint32_t g_size_min, g_size_max;
constexpr uint32_t kSizeMinDefault = 50, kSizeMaxDefault = 150, kSizeLowest = 20, kSizeHighest = 300;

// the soldier's bullet hit handler (0x69100, thiscall on the soldier; the bullet, the collision) begins and ends
void HitBegin(X86Context& ctx, uint32_t soldier, uint32_t bullet, uint32_t collision);
void HitEnd(X86Context& ctx);
// a script event (0x2E850); event 43 during a hit carries the hit record (damage after scaling, side, part)
void ScriptEvent(uint32_t object, uint32_t event, uint32_t record);
// the enemies killed statistic is added to (0x79870, from the script built-in UpdatePlayerStats): the current script
// object's soldier was killed
void Killed();
// after each gameplay frame (0xA8230): a soldier whose kill was counted and whose last hit was to the head gets the
// blood cloud
void Frame(X86Context& ctx);
// game thread: where the line a-b first meets a surface a bullet would stop at (shoot-through surfaces passed), the
// normal facing a; false when it meets none. Works whether blood is on or off (the lighting editor's lamp placing).
bool WorldPoint(X86Context& ctx, const float a[3], const float b[3], float point[3], float normal[3]);

// the decal manager's Init (0x453D0) has run: our bins join its bins in the scene
void DecalsInit(X86Context& ctx);
// the decal manager's Reset (0x44DB0) has run: our splats go too
void DecalsReset();
// a bin's draw: true for one of ours while blood is off (not drawn; its splats are cleared)
bool Hidden(uint32_t bin);
// one of our splat bins
bool Ours(uint32_t bin);

// The head shot blood cloud (blood_cloud.cpp): instanced particle systems built from a copy of one of the level's
// particle records (the game's blood puff by default) with these changes. The scales multiply the record's values.
// Defaults tuned in play 2026-12-08; blood_cloud.toml beside the exe overrides them (its template in blood_cloud.cpp
// repeats these values).
struct CloudParams {
    uint32_t source = 0x6DA45FE8;  // the record's id (the soldier's blood puff)
    bool all_hits = false;         // a cloud at once on every hit, not only fatal head shots (for tuning)
    int systems = 3;               // systems a hit
    float spread = 0.05f;          // metres between them, at random
    int axis = 0;                  // the systems' up axis: 0 the bullet's path, 1 the body's normal, 2 up
    int emission_rate = -1, emission_delay = -1;  // record +0x82/+0x84 (shorts); -1 keeps the record's
    float system_life = 1, particle_life = 0.5f;  // +0x88, +0xE0
    float position_range = 1;                     // +0x9C..+0xA4
    float velocity = 2, velocity_range = 4;       // +0xA8.., +0xB4..
    float acceleration = 1;                       // +0xC0..
    float size = 1;                               // +0xCC..+0xDC
    int64_t colour = 0x610707;                         // 0xRRGGBB replaces the colours' RGB at +0x71, +0x75, +0x7A; -1 keeps
    uint32_t tint = 0xFFFFFF;                     // 0xRRGGBB, then multiplies them
    float alpha = 1;                              // multiplies their alpha
    static constexpr int kSetMax = 16;
    int set_count = 0;                            // raw floats written last: record offset, value
    uint32_t set_at[kSetMax]{};
    float set_value[kSetMax]{};
};
// blood_cloud.toml beside the exe: written with the defaults if missing (at the decal manager's Init); read again on
// the next hit whenever it changes
void CloudFile();
// all_hits from blood_cloud.toml (read again first if it changed)
bool CloudAllHits();
// the cloud at a hit: the contact point and the body's outward normal, the bullet's direction
void Cloud(X86Context& ctx, const float point[3], const float normal[3], const float dir[3]);

// quick save (src/common/quick_save.cpp): the splats', hits' and cloud's host state that goes with guest memory, taken
// with it and put back after it (game thread, the world stopped)
void SaveState(snapshot::Writer& w);
void RestoreState(snapshot::Reader& r);
void SaveCloudState(snapshot::Writer& w);  // blood_cloud.cpp, from SaveState
void RestoreCloudState(snapshot::Reader& r);

}  // namespace blood
