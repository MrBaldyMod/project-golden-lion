// Mouse look: [[hook]]s in config/game.toml add the mouse's counts straight to the local player's yaw and pitch, after
// the game has added recoil to its stick rates and before it clamps and wraps the angles (docs/input.md). The aim is
// 1:1, with none of the stick's dead zones or response curve.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

#include "core/log.h"
#include "cpu/x86_context.h"
#include "fov.h"
#include "kbm.h"

namespace {

// turn per mouse count, before zoom and [mouse] sensitivity
constexpr float kRadiansPerCount = 0.05f * 3.14159265f / 180.0f;
constexpr float kTwoPi = 6.28318531f;
constexpr float kHipFov = 35.0f;  // 0x136484: the view's horizontal half-angle in degrees, unzoomed (camera 0x42790)

// player (the controller's ebx)
constexpr uint32_t kPort = 0x750;         // controller port
constexpr uint32_t kYaw = 0x3E8;          // on foot; turning right lowers it
constexpr uint32_t kPitch = 0x3EC;        // on foot; down is positive
constexpr uint32_t kGunYaw = 0x528;       // mounted gun
constexpr uint32_t kGunPitch = 0x52C;
constexpr uint32_t kFlagsE4 = 0x4E4;      // 0x10: zoom state, the look rates are scaled (0x6243C)
constexpr uint32_t kFlagsE6 = 0x4E6;      // 1: look skipped, 2: zoomed in
constexpr uint32_t kFlagsE8 = 0x4E8;      // 2: doubled look scale
constexpr uint32_t kZoomFov = 0x538;       // the view's half-angle now, degrees
constexpr uint32_t kScopeTarget = 0x53C;   // the scope's half-angle that +0x538 moves to; the d-pad zoom moves it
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
constexpr uint32_t kScopeMin = 0x12D968, kScopeMax = 0x136724;  // floats, 5 and 35: the d-pad zoom's limits (0x61EF3)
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

// [mouse] zoom_sensitivity eases a slowdown: 0 keeps the game's own, as on a controller, 1 none; between, a blend in
// log space. The default of 0.5 takes the square root: a scale of 0.3 becomes 0.55.
float Ease(float scale) {
    if (scale > 0 && scale < 1) scale = std::pow(scale, 1.0f - kbm::ZoomSensitivity());
    return scale;
}

// the game's own scale for the look rates, eased: only in the zoom state (0x62575: by zoom, else the weapon's scale);
// walking uses unscaled rates (0x630F0)
float Zoom(uint8_t* base, uint32_t player) {
    if (!(R8(base, player + kFlagsE4) & 0x10)) return 1;
    uint8_t flags = R8(base, player + kFlagsE6);
    if (flags & 1) return 1;
    int32_t index = int32_t(R32(base, player + kWeaponIndex));
    if (index < 0) return 1;
    uint32_t weapon = R32(base, player + kWeapons + uint32_t(index) * 4);
    if (!weapon) return 1;
    float twice = (R8(base, player + kFlagsE8) & 2) ? 2.0f : 1.0f;
    if (flags & 2) {
        // a scope (Springfield, Gewehr): the game's scale, (fov - 5) * 0.0333 * 0.26 + 0.04, is close to
        // tan(fov) / tan(35°) times its value at the widest view, 0.3. Easing the whole of it left full zoom about three
        // times too fast on screen, so ease only that widest value and keep the zoom's own ratio: the view then moves
        // across the screen at one speed at every zoom level. The ratio is of the views as shown, after the fov
        // setting (fov.cpp).
        float wide = ((kHipFov - 5.0f) * RF(base, kZoomA) * RF(base, kZoomB) + RF(base, kZoomC)) * twice;
        float fov = std::clamp(RF(base, player + kZoomFov), 1.0f, 80.0f);
        return Ease(wide) * fov::ViewTan(fov) / fov::ViewTan(kHipFov);
    }
    float scale = 1;
    if (!R8(base, kNoWeaponScale) && R32(base, weapon + kWeaponKind) == 2) scale = RF(base, weapon + kWeaponScale);
    return Ease(scale * twice);
}

// a zoom_in / zoom_out step multiplies the scope's magnification as shown (tangent of the view's half-angle, after the
// fov setting) by this; six steps cover the scope's range, 35 to 5 degrees, at the default fov
constexpr float kZoomStep = 1.41421356f;

// [controls] zoom_in / zoom_out (the wheel by default) step the scope's zoom while looking through it; the same
// keys' weapon changes are dropped then (src/game/hooks.cpp)
void ScopeZoom(uint8_t* base, uint32_t player) {
    int steps = kbm::TakeZoomSteps();
    if (!steps || !(R8(base, player + kFlagsE4) & 0x10) || (R8(base, player + kFlagsE6) & 3) != 2) return;
    float fov = RF(base, player + kScopeTarget);
    float t = fov::ViewTan(std::clamp(fov, 1.0f, 80.0f)) * std::pow(kZoomStep, float(-steps));
    fov = std::clamp(fov::GameDegrees(t), RF(base, kScopeMin), RF(base, kScopeMax));
    WF(base, player + kScopeTarget, fov);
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
    if (!Local(base, ctx.ebx)) return;
    ScopeZoom(base, ctx.ebx);
    Turn(base, ctx.ebx, kYaw, kPitch, Zoom(base, ctx.ebx));
}

// mounted gun, at 0x62A4B: 1:1, not slowed by the gun's turn speed
void MohfLookMounted(X86Context& ctx, uint8_t* base) {
    if (Local(base, ctx.ebx)) Turn(base, ctx.ebx, kGunYaw, kGunPitch, 1.0f);
}
