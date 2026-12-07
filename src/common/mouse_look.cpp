// Mouse look: [[hook]]s in config/game.toml add the mouse's counts straight to the local player's yaw and pitch, after
// the game has added recoil to its stick rates and before it clamps and wraps the angles (docs/input.md). The aim is
// 1:1, with none of the stick's dead zones or response curve.
#include <cmath>
#include <cstdint>
#include <cstring>

#include "core/log.h"
#include "cpu/x86_context.h"
#include "kbm.h"

namespace {

// turn per mouse count, before zoom and [mouse] sensitivity
constexpr float kRadiansPerCount = 0.05f * 3.14159265f / 180.0f;
constexpr float kTwoPi = 6.28318531f;

// player (the controller's ebx)
constexpr uint32_t kPort = 0x750;         // controller port
constexpr uint32_t kYaw = 0x3E8;          // on foot; turning right lowers it
constexpr uint32_t kPitch = 0x3EC;        // on foot; down is positive
constexpr uint32_t kGunYaw = 0x528;       // mounted gun
constexpr uint32_t kGunPitch = 0x52C;
constexpr uint32_t kFlagsE4 = 0x4E4;      // 0x10: zoom state, the look rates are scaled (0x6243C)
constexpr uint32_t kFlagsE6 = 0x4E6;      // 1: look skipped, 2: zoomed in
constexpr uint32_t kFlagsE8 = 0x4E8;      // 2: doubled look scale
constexpr uint32_t kZoomFov = 0x538;
constexpr uint32_t kWeaponIndex = 0x568;  // -1 for none
constexpr uint32_t kWeapons = 0x56C;      // pointers
// weapon
constexpr uint32_t kWeaponKind = 0x3530;  // 2: has its own look scale
constexpr uint32_t kWeaponScale = 0x350C;
// globals
constexpr uint32_t kPlayers = 0x2FC188 + 8;  // player pointers
constexpr uint32_t kPlayerCount = 0x147C94;
constexpr uint32_t kInvertLook = 0x1B8056;   // byte, the game's invert option
constexpr uint32_t kMultiplayer = 0x1B9635;  // byte; then invert is per port, at 0x2FB893 + port * 0x1C
constexpr uint32_t kPortInvert = 0x2FB893;
constexpr uint32_t kNoWeaponScale = 0x2FA35A;  // byte
constexpr uint32_t kZoomA = 0x13671C, kZoomB = 0x136718, kZoomC = 0x136714;  // zoom look scale terms

uint8_t R8(uint8_t* base, uint32_t va) { return base[va]; }
uint32_t R32(uint8_t* base, uint32_t va) {
    uint32_t v;
    std::memcpy(&v, base + va, 4);
    return v;
}
float RF(uint8_t* base, uint32_t va) {
    float v;
    std::memcpy(&v, base + va, 4);
    return v;
}
void WF(uint8_t* base, uint32_t va, float v) { std::memcpy(base + va, &v, 4); }

// the player the input manager gives port 1, and no other soldier
bool Local(uint8_t* base, uint32_t player) {
    if (R32(base, player + kPort) != 0) return false;
    uint32_t n = R32(base, kPlayerCount);
    for (uint32_t i = 0; i < n && i < 4; i++)
        if (R32(base, kPlayers + i * 4) == player) return true;
    static bool told;
    if (!told) {
        told = true;
        LOGW("mouse look: player %08X on port 1 is not in the player list; mouse look is off for it", player);
    }
    return false;
}

// the game's own scale for the look rates, eased by [mouse] zoom_slowdown: only in the zoom state (0x62575: by zoom, else the weapon's scale);
// walking uses unscaled rates (0x630F0)
float Zoom(uint8_t* base, uint32_t player) {
    if (!(R8(base, player + kFlagsE4) & 0x10)) return 1;
    uint8_t flags = R8(base, player + kFlagsE6);
    if (flags & 1) return 1;
    int32_t index = int32_t(R32(base, player + kWeaponIndex));
    if (index < 0) return 1;
    uint32_t weapon = R32(base, player + kWeapons + uint32_t(index) * 4);
    if (!weapon) return 1;
    float scale = 1;
    if (flags & 2)
        scale = (RF(base, player + kZoomFov) - 5.0f) * RF(base, kZoomA) * RF(base, kZoomB) + RF(base, kZoomC);
    else if (!R8(base, kNoWeaponScale) && R32(base, weapon + kWeaponKind) == 2)
        scale = RF(base, weapon + kWeaponScale);
    if (R8(base, player + kFlagsE8) & 2) scale += scale;
    // [mouse] zoom_slowdown: 1 is the game's own slowdown, as on a controller, 0 none; between, a blend in log space,
    // so a scope stays slower than iron sights. The default of 0.5 takes the square root: a scope's 0.17 becomes 0.41.
    if (scale > 0 && scale < 1) scale = std::pow(scale, kbm::ZoomSlowdown());
    return scale;
}

// adds the mouse to a yaw and pitch pair
void Turn(uint8_t* base, uint32_t player, uint32_t yaw, uint32_t pitch, float scale) {
    int32_t dx, dy;
    if (!kbm::TakeLook(dx, dy)) return;
    float k = kRadiansPerCount * kbm::Sensitivity() * scale;
    bool inverted = R8(base, kMultiplayer) ? R8(base, kPortInvert + R32(base, player + kPort) * 0x1C) != 0
                                           : R8(base, kInvertLook) != 0;
    float invert = inverted ? -1.0f : 1.0f;
    float y = RF(base, player + yaw) - float(dx) * k;
    y = std::fmod(y, kTwoPi);  // the game keeps yaw within one turn either way
    WF(base, player + yaw, y);
    WF(base, player + pitch, RF(base, player + pitch) + float(dy) * k * invert);  // the game clamps it next
}

}  // namespace

// on foot, at 0x6351A
void MohfLookOnFoot(X86Context& ctx, uint8_t* base) {
    if (Local(base, ctx.ebx)) Turn(base, ctx.ebx, kYaw, kPitch, Zoom(base, ctx.ebx));
}

// mounted gun, at 0x62A4B: 1:1, not slowed by the gun's turn speed
void MohfLookMounted(X86Context& ctx, uint8_t* base) {
    if (Local(base, ctx.ebx)) Turn(base, ctx.ebx, kGunYaw, kGunPitch, 1.0f);
}
