#pragma once
#include <cstdint>

struct X86Context;

// Blood (docs/blood.md, M11): splats on the walls behind soldiers hit by bullets, drawn as a decal bin of our own with
// textures from resources\blood\wall\.
namespace blood {

// settings.toml: blood (PC Options > Display), blood_splats, blood_brightness. Off, the hit hooks return at once and
// nothing is loaded; turned off in play, the splats go.
extern bool g_enabled;
extern uint32_t g_splats_kept;   // splats kept before the oldest goes, taken when blood is first on
extern uint32_t g_brightness;    // percent: the splats' vertex colour (decals are drawn unlit)
constexpr uint32_t kSplatsDefault = 128, kSplatsMin = 16, kSplatsMax = 512, kBrightnessMin = 10;

// the soldier's bullet hit handler (0x69100, thiscall on the soldier; the bullet, the collision) begins and ends
void HitBegin(X86Context& ctx, uint32_t soldier, uint32_t bullet, uint32_t collision);
void HitEnd(X86Context& ctx);
// a script event (0x2E850); event 43 during a hit carries the hit record (damage after scaling, side, part)
void ScriptEvent(uint32_t object, uint32_t event, uint32_t record);

// the decal manager's Init (0x453D0) has run: our bins join its bins in the scene
void DecalsInit(X86Context& ctx);
// the decal manager's Reset (0x44DB0) has run: our splats go too
void DecalsReset();
// a bin's draw: true for one of ours while blood is off (not drawn; its splats are cleared)
bool Hidden(uint32_t bin);

}  // namespace blood
