// Lighting (lighting.h, docs/lighting.md).
//
// In play the world is drawn into the frame's target with depth, then the depth alone is cleared (flags 1) and the
// first-person weapon drawn, then the HUD (pretransformed, no depth test). So the world's depth is whole just before
// that clear; a frame with no weapon (cutscenes) reaches the HUD with it instead. Our passes run at whichever comes
// first, so the weapon and the HUD are drawn over what they make.
//
// The world's vertex programs take the clip position as c0..c3 (rows: clip.x = dot(c0, position) and so on). The
// static level is drawn with no world matrix of its own, so the most common c0..c3 of a frame's world draws is its
// view x projection. Taken from the draws themselves it always belongs to the frame being drawn, which a read of the
// camera (0x2FBEA0 +0x100) from the render thread would not. Its inverse takes a pixel's clip position (x and y from
// the pixel, z from the depth buffer, stored reversed: 1 - z/w) back to the world.
//
// Atmosphere: god rays are a half-size pass into our own texture: each pixel walks toward the sun's place on screen,
// adding up what shines on the way (sky pixels, no depth, brighter than a threshold, plus a disc at the sun if the
// level asks for one), each step weighing less. A full-size pass then adds them, in the sun's colour, over the frame
// with the fog (by distance from the eye, past a start) laid on first.
//
// Dynamic lights: the game keeps its lights (CLight-like objects, 0xB0 bytes, vtable 0x12F898 and subclasses) in two
// pools of the light manager 0x19A1F8, each a list of the live ones (heads 0x19A22C and 0x19A240, next at +0xA0).
// A light's matrix is at +0x30 (its owner sets it, vtable +0xE0; the place is the last row, +0x60), its colour at
// +0x70 (RGBA, the template's colour bytes times its intensity for the animation frame, 0x43290) and its radius at
// +0x84 (template +0x2E / 16; vtable +0x48 tests that sphere against the view). After each gameplay frame the game
// thread copies them; the composite pass adds each one's light to the world's pixels within its radius, by the
// distance and the surface's normal (rebuilt from the depth), times the pixel's own colour plus a little so dark
// places still catch it.
#include "lighting.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <toml++/toml.hpp>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <sstream>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "gpu/ext.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "blood.h"
#include "frame_rate.h"
#include "smaa.h"
#include "widescreen.h"

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

namespace lighting {

bool g_atmosphere = false;
bool g_lights = false;
bool g_ssao = false;
bool g_shadows = false;
bool g_vfog = false;
bool g_editing = false;
int g_check_view = kOff;
int g_lamp_selected = -1;

namespace {

constexpr uint32_t kZAlways = 0x207;       // NV2A depth function
constexpr uint32_t kZUseW = 2;             // D3DZB_USEW
constexpr uint32_t kClearZ = 0x01, kClearTarget = 0xF0;
constexpr uint32_t kC0 = 96;               // c0 in State::vsc (hardware order, register + 96)
constexpr uint32_t kMainCamera = 0x2FBEA0;  // its view x projection at +0x100 (row vectors), for the check log
// the game state object 0x2FA430: mission +4, level +8 (getters 0x79600 / 0x79610; the level load 0x443A0 builds
// data\<mission>\<mission>_<level>\ from them)
constexpr uint32_t kMission = 0x2FA434, kLevelNumber = 0x2FA438;
constexpr int kCandidates = 8;
constexpr float kPi = 3.14159265f;
constexpr DXGI_FORMAT kRaysFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT kShadowFormat = DXGI_FORMAT_R16_FLOAT;
// the light manager's lists of live lights (heads), the next light at +0xA0
constexpr uint32_t kLightLists[2] = {0x19A22C, 0x19A240};
constexpr uint32_t kLightNext = 0xA0, kLightPlace = 0x60, kLightColour = 0x70, kLightRadius = 0x84;
constexpr uint32_t kLightTemplate = 0x90;
constexpr int kMaxLights = 64;  // drawn a frame, the nearest the eye first (the pass takes up to 1024 floats)
constexpr float kAoMostAcross = 0.08f;  // the occlusion's radius on screen at most, of the frame's height (up close)
constexpr float kMergeDistance = 0.5f;  // lights closer than this are drawn as one (the windmill's flame bursts)
constexpr float kShadowThickness = 0.5f;  // units in front of a light's line that still block it (more far off)
constexpr float kLightLift = 0.08f;  // added to the pixel's colour before the light multiplies it
constexpr float kFogSky = 150;      // units of height fog in front of the sky
// our own lights: muzzle flashes (each shot, 0x99596) and explosions (new particle systems by record id)
constexpr uint32_t kWeaponOwner = 0x300;      // weapon: the soldier holding it
constexpr uint32_t kWeaponType = 0x2E4;       // weapon: its type (the player's slot); 33 and 34 are grenades
constexpr uint32_t kSoldierMatrix = 0x22B0;   // a soldier's matrix: rows +0x22B0, +0x22C0 (front), +0x22D0, place
constexpr uint32_t kSoldierPlace = 0x22E0;    // +0x22E0 (its vtable +0x38 GetPosition, 0x560E0)
constexpr uint32_t kCameraWorld = 0x2FBEA0 + 0x40;  // the main camera's matrix: right, forward, up, place
constexpr uint32_t kPlayers = 0x2FC188 + 8, kPlayerCount = 0x147C94;
constexpr uint32_t kPaused = 0x2FA370 + 0x6C;  // byte
// the particle systems' live lists (manager 0x1B4C40 +0x54, next +0x120; whole-record pool +0x68, next +0x100);
// a system keeps its matrix at +0x90 (place +0xC0) and its record at +0xF0 (id at +0x48)
constexpr struct {
    uint32_t head, next;
} kEffectLists[2] = {{0x1B4C94, 0x120}, {0x1B4CA8, 0x100}};
constexpr uint32_t kEffectPlace = 0xC0, kEffectRecord = 0xF0, kRecordId = 0x48;
constexpr uint32_t kRecordLife = 0x88, kRecordColour = 0x71;  // the system's life (0: runs until removed); RGB bytes
struct EffectLight {
    uint32_t id;
    uint32_t colour;  // RRGGBB at full strength
    float strength, radius, seconds;
    float up;  // raised this far above the effect's place (blasts sit on the ground)
};
// particle records that get a light (the ids are the same in every level), each the additive white flash of an
// explosion seen with the rest of it in play (docs/lighting.md)
constexpr EffectLight kEffectLights[] = {
    {0x25577D51, 0xFFB060, 3.0f, 12.0f, 0.35f, 1.0f},  // shell / mortar blasts
    {0x2710573F, 0xFFA050, 4.0f, 16.0f, 0.5f, 0.5f},   // larger blasts: barrels, vehicles, scripted
    // flame bursts the game makes many a second along something burning (the windmill's sails): short lights
    // that overlap into a glow following them
    {0xAC887211, 0xFF8C3C, 0.5f, 9.0f, 0.8f, 0.0f},
};
// a fire: a system that runs until removed whose first colour is a warm yellow; lit while it lives, flickering
// by the flame's size (the largest of the record's sizes +0xCC..+0xD8): a campfire about 0.9, a burning haybale 3.7
constexpr uint32_t kRecordSizes = 0xCC;
constexpr uint32_t kFireColour = 0xFF9040;
constexpr int kMaxFires = 64;  // the render takes the nearest
constexpr uint32_t kMuzzleColour = 0xFFC070;
constexpr float kMuzzleStrength = 1.6f, kMuzzleRadius = 5.0f, kMuzzleSeconds = 0.07f;
constexpr float kEnemyMuzzleRadius = 2.5f;  // other soldiers' flashes reach half as far

// ---- shaders ----

// shared: t0 the world's depth, inv the inverse view x projection's rows, opt.yz the target's size in pixels
const char* kCommonHlsl = R"(
Texture2D<float> depth : register(t0);
Texture2D scene : register(t1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float Depth(int2 px, float2 size) { return depth.Load(int3(clamp(px, int2(0, 0), int2(size) - 1), 0)); }
// a pixel's world position; depth is stored reversed, 1 - z/w, and m's rows take it as it is
float3 WorldAt(float4 m[4], int2 px, float d, float2 size) {
    float2 ndc = (float2(px) + 0.5) / size * float2(2, -2) + float2(-1, 1);
    float4 c = float4(ndc, d, 1);  // m takes the stored depth (see Invert)
    float4 p = float4(dot(m[0], c), dot(m[1], c), dot(m[2], c), dot(m[3], c));
    return p.xyz / p.w;
}
float3 World(float4 m[4], int2 px, float2 size) { return WorldAt(m, px, Depth(px, size), size); }
// the depth with the level's hairline cracks between polygons (1-2 pixels, the sky or something far behind showing
// through) filled from the surface either side. axis: the offset to a pixel of that surface, 0 when not a crack.
// A plane's stored depth is linear across the screen, so the middle of the two sides is its depth.
float Filled(int2 px, float2 size, out int2 axis) {
    float d = Depth(px, size);
    axis = int2(0, 0);
    // open sky (or anything with no nearer pixel 2 away across and down): no crack; a crack 1-2 pixels wide has
    // surface on one of them
    if (!(max(max(Depth(px + int2(2, 0), size), Depth(px - int2(2, 0), size)),
              max(Depth(px + int2(0, 2), size), Depth(px - int2(0, 2), size))) > d)) return d;
    static const int2 kAxes[4] = {int2(1, 0), int2(0, 1), int2(1, 1), int2(1, -1)};
    [unroll] for (int s = 1; s <= 2; s++) {
        [unroll] for (int k = 0; k < 4; k++) {
            int2 o = kAxes[k] * s;
            float a = Depth(px + o, size), b = Depth(px - o, size);
            float lo = min(a, b), hi = max(a, b);
            // both sides nearer than this pixel by a margin, and about as near as each other (one surface)
            if (lo > 0 && hi - lo < hi * 0.1 && d < lo * 0.98) {
                axis = a >= b ? o : -o;
                return (a + b) * 0.5;
            }
        }
    }
    return d;
}
// the height fog (f: density a unit at the base height, how fast it thins above it, the base height): denser below the
// base, up to 8 times
float FogDensity(float4 f, float z) { return f.x * exp(clamp(-f.y * (z - f.z), -30, 2.08)); }
// the fog between a and b (optical depth), in closed form for the exponential with height (the cap below the base
// left out but for the start point's density)
float FogDepth(float4 f, float3 a, float3 b) {
    float k = f.y * (b.z - a.z);
    float along = abs(k) > 1e-4 ? (1 - exp(-clamp(k, -30, 30))) / k : 1;
    return min(FogDensity(f, a.z) * length(b - a) * max(along, 0), 60);
}
// how much of the line from e (direction v, length len) is above the water at height wz: none with the eye under it,
// up to where it goes in from above. The fog is air's: the water's surface writes no depth, so the line ran on to
// the bottom through fog that lit the water up
float AboveWater(float3 e, float3 v, float len, float wz) {
    if (e.z <= wz) return 0;
    return v.z < -1e-6 ? min(len, (e.z - wz) / -v.z) : len;
}
// the eye: its clip position is (0, 0, z, 0)
float3 Eye(float4 m[4]) {
    float4 e = float4(m[0].z, m[1].z, m[2].z, m[3].z);
    return e.xyz / e.w;
}
// the surface's normal at c (the pixel's world position), facing the eye; from the nearer neighbour on each axis, so
// an edge takes the surface the pixel is on
float3 Normal(float4 m[4], int2 px, float3 c, float2 size) {
    float3 r = World(m, px + int2(1, 0), size) - c, l = c - World(m, px - int2(1, 0), size);
    float3 u = World(m, px + int2(0, 1), size) - c, d = c - World(m, px - int2(0, 1), size);
    // a neighbour with no depth (the sky) is far off or not finite: the other side is taken
    float3 dx = !(dot(r, r) >= dot(l, l)) ? r : l;
    float3 dy = !(dot(u, u) >= dot(d, d)) ? u : d;
    float3 n = cross(dx, dy);
    float len2 = dot(n, n);
    // no surface to be had (a sliver against the sky, steps along one line): facing the eye. Measured against the
    // steps' own lengths: near the eye at a high resolution neighbours are under a millimetre apart, and a fixed
    // floor on len2 turned every normal there to the eye (a floor up close shaded itself by its occlusion)
    float steps = dot(dx, dx) * dot(dy, dy);
    n = steps > 0 && len2 > steps * 1e-6 && len2 < 1e30 ? n * rsqrt(len2) : normalize(Eye(m) - c);
    return dot(n, Eye(m) - c) < 0 ? -n : n;
}
)";

// check view: t1 the frame so far; opt.x the view
const char* kCheckBody = R"(
cbuffer P : register(b1) { float4 inv[4]; float4 opt; };
float4 check(O i) : SV_Target {
    int2 px = int2(i.p.xy);
    float3 col = scene.Load(int3(px, 0)).rgb;
    float d = Depth(px, opt.yz);
    float3 w = World(inv, px, opt.yz);
    float3 fw = max(fwidth(w), 1e-4);
    float dist = length(w - Eye(inv));
    float dw = max(fwidth(dist), 1e-4);
    int view = (int)opt.x;
    int2 axis;
    Filled(px, opt.yz, axis);
    if (view == 2 && any(axis != 0)) return float4(1, 0, 1, 1);  // a crack the lights fill: magenta
    if (d <= 0) return float4(col * 0.3, 1);  // nothing with depth here (the sky): dimmed
    if (view == 1) {
        // a line each game unit, brighter each 10; x red, y green, z blue. They must stay put on the surfaces as the
        // camera moves.
        float3 l1 = 1 - saturate(abs(frac(w + 0.5) - 0.5) / (fw * 1.2));
        float3 l10 = 1 - saturate(abs(frac(w / 10 + 0.5) - 0.5) / (fw / 10 * 2.5));
        float3 l = max(l1 * 0.55, l10);
        float3 axis = float3(1, 0.2, 0.2) * l.x + float3(0.2, 1, 0.2) * l.y + float3(0.3, 0.5, 1) * l.z;
        return float4(lerp(col * 0.6, saturate(axis), saturate(max(l.x, max(l.y, l.z)))), 1);
    }
    if (view == 2) return float4(Normal(inv, px, w, opt.yz) * 0.5 + 0.5, 1);  // world normal: a floor keeps its colour as you turn
    // distance from the eye: fades over about 40 units, a band every 10
    float g = exp(-dist / 40);
    float band = 1 - saturate(abs(frac(dist / 10 + 0.5) - 0.5) / (dw / 10 * 1.5));
    return float4(lerp(g.xxx, float3(1, 0.6, 0.1), band * 0.8), 1);
}
)";

// the half-size pass: god rays in rgb, ambient occlusion in a. sun.xy the sun's place (0..1 of the frame), sun.z the
// rays' strength faded by where it is, sun.w the frame's width over height; ray: length, decay, threshold, glow;
// size: the frame's size, the sun's radius, rays on; inv: the inverse view x projection (taking the stored depth);
// vp0, vp3: the view x projection's x and w rows; ao: strength, radius (units), most pixels across, on;
// sunc: the rays' colour times strength; vf: the height fog (density, falloff, base height) and the lights' glow in
// it; vg: the glow's forward bias, light count, units of fog in front of the sky, glow on; rx: units of air in front
// of a surface for 63% of the rays on it; lt: the lights
const char* kRaysBody = R"(
cbuffer P : register(b1) {
    float4 sun; float4 ray; float4 size; float4 inv[4]; float4 vp0; float4 vp3; float4 ao; float4 sunc; float4 vf;
    float4 vg; float4 rx; float4 lt[128];
};
static const int kSteps = 48;
Texture2D skytex : register(t2);  // the sky pass's texels: the bright sky's colour, a 1 where sky
// the sky's colour at a full size pixel where bright enough to throw rays, a 1 where it's sky (0 none); the sky pass
// keeps it at half size for the rays' steps (6 loads a step else, the most of a sky view's cost)
float4 SkyAt(int2 px) {
    if (Depth(px, size.xy) > 0) return 0;  // something in front of the sky
    // a hairline crack between a wall's polygons shows the sky too: sky only where the pixels 3 away across and down
    // are sky as well (a crack is 1-2 pixels wide), else each crack threw a streak across the wall
    static const int2 kAround[4] = {int2(3, 0), int2(-3, 0), int2(0, 3), int2(0, -3)};
    [unroll] for (int a = 0; a < 4; a++)
        if (Depth(px + kAround[a], size.xy) > 0) return 0;
    float3 c = scene.Load(int3(px, 0)).rgb;
    float l = max(c.r, max(c.g, c.b));
    float s = saturate((l - ray.z) / max(1 - ray.z, 1e-3));
    return float4(c * s, 1);
}
float4 sky(O i) : SV_Target { return SkyAt(int2(i.p.xy) * 2); }
// what the sky throws at a step (uv over the frame): its bright colour, and the sun's glow where it's sky
float3 Shine(float2 uv) {
    int2 half_size = max(int2(size.xy) >> 1, int2(1, 1));
    float4 t = skytex.Load(int3(clamp(int2(uv * half_size), int2(0, 0), half_size - 1), 0));
    float2 dv = (uv - sun.xy) * float2(sun.w, 1);
    float g = ray.w * pow(saturate(1 - length(dv) / max(size.z, 1e-3)), 2);
    return t.rgb + t.a * g;
}
static const int kAoSamples = 12;
// the samples' turn and spacing per half-size pixel, from a 4 x 4 ordered pattern: the composite's blur covers
// exactly 4 x 4 texels, so every blurred pixel sees all 16 turns once and the pattern cancels (a hash per pixel left
// grain that swam as the view moved)
static const float kAoTurn[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
// how open the pixel's surface is to the sky, 1 open: points of the world around it, within ao.y units, that stand
// above its surface shade it, nearer and more overhead more (scalable ambient obscurance)
float Ambient(int2 px, int2 hp) {
    float j = (kAoTurn[(hp.y & 3) * 4 + (hp.x & 3)] + 0.5) / 16;
    float jr = frac(j * 4 + 0.375);  // the spacing: four steps, crossed with the turn
    if (Depth(px, size.xy) <= 0) return 1;
    float3 c = World(inv, px, size.xy);
    float3 n = Normal(inv, px, c, size.xy);
    float w = dot(vp3, float4(c, 1));
    if (!(w > 1e-4)) return 1;
    // the radius on screen, in pixels; up close it would cover much of the frame, so it is held to ao.z and the
    // radius in the world shrinks with it (else everything near the eye, a door jamb or the floor when crouched,
    // shaded at full weight inside the few pixels sampled: dark patches that moved with the view)
    float across = ao.y * length(vp0.xyz) / w * size.x * 0.5;
    float r = ao.y * min(1, ao.z / max(across, 1e-3));
    across = min(across, ao.z);
    if (across < 2) return 1;
    float sum = 0;
    for (int k = 0; k < kAoSamples; k++) {
        float a = (j + k * 0.618034) * 6.2831853;  // a spiral turned by the pixel's place in the pattern
        float t = (k + jr) / kAoSamples;
        int2 q = px + int2(float2(cos(a), sin(a)) * sqrt(t) * across);
        if (Depth(q, size.xy) <= 0) continue;
        float3 v = World(inv, q, size.xy) - c;
        float v2 = dot(v, v);
        if (!(v2 > 1e-8 && v2 < r * r)) continue;
        sum += max(dot(v, n) * rsqrt(v2) - 0.1, 0) * (1 - v2 / (r * r));
    }
    return saturate(1 - ao.x * 2 * sum / kAoSamples);
}
static const int kGlowSteps = 6;
// the light the fog throws toward the eye along the line from e (direction v, length len): each light's stretch of the
// line inside its radius, a few steps, its falloff as on the surfaces, more when looking toward it (Henyey-Greenstein
// with vg.x, 1 for all angles at 0), the fog's density there and what of it reaches the eye
float3 Glow(float3 e, float3 v, float len) {
    float3 sum = 0;
    float g = vg.x;
    int count = (int)vg.y;
    for (int k = 0; k < count; k++) {
        float4 a = lt[k * 2];
        float3 oc = e - a.xyz;
        float b = dot(oc, v), c = dot(oc, oc) - a.w * a.w, h = b * b - c;
        if (!(h > 0)) continue;
        h = sqrt(h);
        float t0 = max(-b - h, 0), t1 = min(-b + h, len);
        if (!(t1 > t0)) continue;
        float seg = (t1 - t0) / kGlowSteps;
        float acc = 0;
        [loop] for (int s = 0; s < kGlowSteps; s++) {
            float3 q = e + v * (t0 + (s + 0.5) * seg);
            float3 to = a.xyz - q;
            float r = length(to);
            float fall = saturate(1 - r / a.w);
            float cosv = dot(v, to / max(r, 1e-3));
            float phase = (1 - g * g) / pow(max(1 + g * g - 2 * g * cosv, 1e-4), 1.5);
            acc += fall * fall * phase * FogDensity(vf, q.z) * exp(-FogDepth(vf, e, q));
        }
        sum += lt[k * 2 + 1].rgb * acc * seg;
    }
    return sum * vf.w;
}
float4 rays(O i) : SV_Target {
    // each pixel starts a little along its first step (a hash of the pixel), so the steps don't show as bands
    float j = frac(52.9829189 * frac(dot(i.p.xy, float2(0.06711056, 0.00583715))));
    int2 px = int2(i.p.xy) * 2;
    float occ = ao.w > 0 ? Ambient(px, int2(i.p.xy)) : 1;
    float3 light = 0;
    float d = Depth(px, size.xy);
    float3 e = Eye(inv);
    float3 to = (d > 0 ? WorldAt(inv, px, d, size.xy) : WorldAt(inv, px, 0.5, size.xy)) - e;
    float len = d > 0 ? length(to) : vg.z;
    if (vg.w > 0) {
        float3 v = to / max(length(to), 1e-6);
        float3 g = Glow(e, v, AboveWater(e, v, len, rx.y));
        if (all(g >= 0) && all(g < 1e4)) light = g;
    }
    if (!(size.w > 0)) return float4(light, occ);
    // the rays are light in the air between the eye and the surface: a wall close by has little air in front of it,
    // so it takes little of them (else rays from the sky beyond its edge streaked over it)
    float air = d > 0 ? 1 - exp(-len / max(rx.x, 0.1)) : 1;
    if (!(air >= 0 && air <= 1)) air = 1;
    float2 step = (sun.xy - i.uv) * ray.x / kSteps;
    float2 uv = i.uv + step * j;
    float3 acc = 0;
    float w = 1, total = 0;
    for (int k = 0; k < kSteps; k++) {
        // the line leaves the frame toward a sun off it: the rest is off it too, so only what was on it counts
        if (any(uv < 0) || any(uv >= 1)) break;
        acc += Shine(uv) * w;
        total += w;
        w *= ray.y;
        uv += step;
    }
    return float4(light + (total > 0 ? acc / total * sun.z * air : 0) * sunc.rgb, occ);
}
)";

// the frame with the lights, the fog and the rays: t2 the rays and the lights' glow in the fog (half size, filtered,
// coloured already); aof: the occlusion's fade, x units from the eye where it is gone (from half that, 0 none); fogc the fog's colour and its density a unit; fogp: start, rays on, ambient occlusion on (in t2's a),
// the occlusion alone shown (check view);
// lp: light count, strength, lift; vp0, vp1, vp3: the view x projection's x, y and w rows; cs: contact shadow
// strength (0 off), length (units), thickness (units), from the half-size pass (t3) when w is on; vf: the height fog (density, falloff, base height, units of it
// in front of the sky); vfc: its colour, on;
// lt: each light's place and radius, then its colour; opt.x the water's height (no height fog under it), opt.yz
// the frame's size
const char* kCompositeBody = R"(
cbuffer P : register(b1) {
    float4 inv[4]; float4 opt; float4 aof; float4 fogc; float4 fogp; float4 lp; float4 vp0; float4 vp1; float4 vp3;
    float4 cs; float4 vf; float4 vfc; float4 lt[128];
};
Texture2D raytex : register(t2);
Texture2D shadowtex : register(t3);  // the half-size shadow pass's factor (cs.w on)
static const int kShadowSteps = 16;
static const float kShadowTurn[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
// how much of a light reaches the point w: 1 all, down to 1 - cs.x when something on screen stands between them. The line
// toward the light (up to cs.y units, short of the light) is stepped over on the screen; at each step the frame's
// own surface there is nearer the eye than the line, but by less than a thickness (cs.z, more far off), so it
// stands in the way rather than far in front of it. A step only just in the way (by little more than the bias, or near
// the thickness) counts partly, so a shadow's edge fades over a pixel or two instead of each pixel's steps (which start
// at different places, j) giving all or nothing: dotted edges. o: w lifted off its own surface; j: where the steps
// start (0..1)
float Shadow(float3 o, float3 l, float dist, float j) {
    float len = min(dist * 0.9, cs.y);
    float hit = 0;
    [loop] for (int k = 0; k < kShadowSteps; k++) {
        float t = (k + j) / kShadowSteps;
        float4 p = float4(o + l * (len * t * t), 1);  // closer together near the point: small things count there
        float cw = dot(vp3, p);
        if (!(cw > 1e-3)) break;
        float2 ndc = float2(dot(vp0, p), dot(vp1, p)) / cw;
        if (any(abs(ndc) >= 1)) break;  // off the screen: nothing known past here
        int2 q = int2((ndc * float2(0.5, -0.5) + 0.5) * opt.yz);
        float d = Depth(q, opt.yz);
        if (!(d > 0)) continue;  // the sky
        float sw = dot(vp3, float4(WorldAt(inv, q, d, opt.yz), 1));
        float in_front = cw - sw;
        float bias = 0.02 + cw * 0.01, thick = cs.z + cw * 0.02;
        float a = saturate((in_front - bias) / bias) * saturate((thick - in_front) / (thick * 0.3));
        hit = max(hit, a);
        if (hit >= 1) break;
    }
    return 1 - cs.x * hit;
}
// a crack pixel (axis != 0) takes the normal of the surface beside it: its own neighbours along the crack are cracks.
// shade: with the contact shadows (else plain, the half-size shadow pass's factor is applied after); turn: the pixel
// the shadow steps' start pattern is taken from; plain: the light without shadows
float3 Lit(int2 px, float3 w, int2 axis, bool shade, int2 turn, out float3 plain) {
    int2 at = px + axis;
    float3 n = Normal(inv, at, any(axis != 0) ? World(inv, at, opt.yz) : w, opt.yz);
    float eye_w = dot(vp3, float4(w, 1));
    float3 o = w + n * (0.01 + 0.004 * eye_w);
    float j = (kShadowTurn[(turn.y & 3) * 4 + (turn.x & 3)] + 0.5) / 16;
    // shadows cost 16 steps a light, so only the two strongest lights on the pixel get their own; the rest share one,
    // toward their middle weighted by how much each adds (a cluster of lamps is close to one light there)
    float3 top[2] = {float3(0, 0, 0), float3(0, 0, 0)};
    float topv[2] = {0, 0};
    float3 topd[2] = {float3(0, 0, 0), float3(0, 0, 0)};
    float3 rest = 0, restp = 0;
    float restv = 0;
    int count = (int)lp.x;
    for (int k = 0; k < count; k++) {
        float4 a = lt[k * 2];
        float3 d = a.xyz - w;
        float r2 = dot(d, d);
        if (r2 >= a.w * a.w) continue;
        float dist = sqrt(r2);
        float fall = 1 - dist / a.w;
        // facing the light, softened: the rebuilt normals are rough and the game's own lights are soft
        float facing = saturate(dot(n, d / max(dist, 1e-3)) * 0.75 + 0.25);
        float3 add = lt[k * 2 + 1].rgb * fall * fall * facing;
        float v = max(add.r, max(add.g, add.b));
        // into the two strongest; the one pushed out goes to the rest
        float3 out_add = add, out_d = d;
        float out_v = v;
        if (v > topv[0]) {
            out_add = top[1]; out_d = topd[1]; out_v = topv[1];
            top[1] = top[0]; topd[1] = topd[0]; topv[1] = topv[0];
            top[0] = add; topd[0] = d; topv[0] = v;
        } else if (v > topv[1]) {
            out_add = top[1]; out_d = topd[1]; out_v = topv[1];
            top[1] = add; topd[1] = d; topv[1] = v;
        }
        rest += out_add;
        restp += (w + out_d) * out_v;
        restv += out_v;
    }
    plain = top[0] + top[1] + rest;
    if (!shade || !(cs.x > 0)) return plain;
    // only where a light would show: the steps cost
    [unroll] for (int t = 0; t < 2; t++) {
        if (topv[t] > 0.01) {
            float dist = length(topd[t]);
            top[t] *= Shadow(o, topd[t] / max(dist, 1e-3), dist, j);
        }
    }
    if (max(rest.r, max(rest.g, rest.b)) > 0.01 && restv > 0) {
        float3 d = restp / restv - w;
        float dist = length(d);
        if (dist > 1e-3) rest *= Shadow(o, d / dist, dist, j);
    }
    return top[0] + top[1] + rest;
}
// the half-size occlusion around the pixel, averaged over the 4 x 4 texels centred on it (the samples' pattern
// repeats every 4, so it cancels), each only where its depth is the pixel's own (within 3%): no darkening across an
// object's edge
float Smoothed(Texture2D tex, int c, int2 px, float d) {
    int2 half_size = max(int2(opt.yz) >> 1, int2(1, 1));
    int2 start = (px >> 1) - 2 + (px & 1);  // an even pixel's texels -2..1, an odd one's -1..2
    float sum = 0, wsum = 0;
    [unroll] for (int y = 0; y < 4; y++) {
        [unroll] for (int x = 0; x < 4; x++) {
            int2 t = clamp(start + int2(x, y), int2(0, 0), half_size - 1);
            float td = Depth(t * 2, opt.yz);
            float wt = abs(td - d) <= d * 0.03 ? 1 : 0;
            sum += tex.Load(int3(t, 0))[c] * wt;
            wsum += wt;
        }
    }
    return wsum > 0 ? sum / wsum : 1;
}
float Occlusion(int2 px, float d) { return Smoothed(raytex, 3, px, d); }
// the occlusion faded with the distance: far off its few pixels a sample shade patchily, and the fog's edge shows it
float FadedOcclusion(int2 px, float d, float3 w) {
    float fade = aof.x > 0 ? saturate((aof.x - length(w - Eye(inv))) / (aof.x * 0.5)) : 1;
    return fade > 0 ? lerp(1, Occlusion(px, d), fade) : 1;
}
// the rays and the glow at the pixel, from the half-size texels around it (as a filter would weigh them), each only
// where its depth is the pixel's own: a plain filter gave a near object's edge the rays of the sky beside it, fringes
// that crawled as the view moved (parallax). The sky matches the sky.
float3 RaysAt(int2 px, float d) {
    int2 half_size = max(int2(opt.yz) >> 1, int2(1, 1));
    float2 hp = (float2(px) + 0.5) * 0.5 - 0.5;  // the pixel's centre in half-size texels
    int2 base = int2(floor(hp));
    float2 f = hp - base;
    float3 sum = 0;
    float wsum = 0;
    [unroll] for (int y = 0; y < 2; y++) {
        [unroll] for (int x = 0; x < 2; x++) {
            int2 t = clamp(base + int2(x, y), int2(0, 0), half_size - 1);
            float td = Depth(t * 2, opt.yz);
            bool same = d > 0 ? abs(td - d) <= d * 0.03 : !(td > 0);
            float w = (x ? f.x : 1 - f.x) * (y ? f.y : 1 - f.y) + 1e-3;
            if (!same) continue;
            sum += raytex.Load(int3(t, 0)).rgb * w;
            wsum += w;
        }
    }
    // no texel at its depth (a sliver thinner than a half-size texel): the nearest one
    return wsum > 0 ? sum / wsum : raytex.Load(int3(clamp(int2(hp + 0.5), int2(0, 0), half_size - 1), 0)).rgb;
}
// the contact shadows at half size, a quarter of the steps: how much of the pixel's light gets through them (its
// lights weighed by their brightness), smoothed back to full size like the occlusion. The 4 x 4 start pattern
// repeats every 4 texels, which that 4 x 4 average evens out
float4 shadows(O i) : SV_Target {
    int2 hp = int2(i.p.xy);
    int2 px = hp * 2;
    int2 axis;
    float d = Filled(px, opt.yz, axis);
    if (!(d > 0)) return 1;
    float3 plain;
    float3 lit = Lit(px, WorldAt(inv, px, d, opt.yz), axis, true, hp, plain);
    float pv = max(plain.r, max(plain.g, plain.b));
    float lv = max(lit.r, max(lit.g, lit.b));
    float v = pv > 1e-4 ? saturate(lv / pv) : 1;
    return float4(v >= 0 && v <= 1 ? v : 1, 0, 0, 1);
}
float4 composite(O i) : SV_Target {
    int2 px = int2(i.p.xy);
    float4 col = scene.Load(int3(px, 0));
    int2 axis;
    float d = Filled(px, opt.yz, axis);
    if (fogp.w > 0 && !(d > 0)) return float4(1, 1, 1, 1);
    if (d > 0) {
        float3 w = WorldAt(inv, px, d, opt.yz);
        if (fogp.w > 0) return float4(FadedOcclusion(px, d, w).xxx, 1);  // the occlusion check view
        if (fogp.z > 0) col.rgb *= FadedOcclusion(px, d, w);  // the baked light, before the lights add theirs
        if (lp.x > 0) {
            float3 plain;
            float3 light = Lit(px, w, axis, cs.w <= 0, px, plain);
            if (cs.w > 0) light *= Smoothed(shadowtex, 0, px, d);
            // the surface's colour, half from its neighbourhood: a dark seam or gap in a texture isn't made to stand
            // out more as the light gets stronger
            float3 near = (scene.Load(int3(px + int2(2, 0), 0)).rgb + scene.Load(int3(px - int2(2, 0), 0)).rgb +
                           scene.Load(int3(px + int2(0, 2), 0)).rgb + scene.Load(int3(px - int2(0, 2), 0)).rgb) * 0.25;
            // a crack shows what's behind: the surface's colour is all from its neighbourhood
            float3 add = light * lp.y * (lerp(col.rgb, near, any(axis != 0) ? 1.0 : 0.5) + lp.z);
            if (all(add >= 0) && all(add < 1e4)) col.rgb += add;
        }
        if (fogc.w > 0) {
            float f = 1 - exp(-max(length(w - Eye(inv)) - fogp.x, 0) * fogc.w);
            col.rgb = lerp(col.rgb, fogc.rgb, f);
        }
    }
    if (vfc.w > 0 && fogp.w <= 0) {
        // the height fog between the eye and the surface (the sky: vf.w units of it), its colour where it hides
        float3 e = Eye(inv);
        float3 to = (d > 0 ? WorldAt(inv, px, d, opt.yz) : WorldAt(inv, px, 0.5, opt.yz)) - e;
        float3 v = to / max(length(to), 1e-6);
        float len = AboveWater(e, v, d > 0 ? length(to) : vf.w, opt.x);
        float t = exp(-FogDepth(vf, e, e + v * len));
        if (t >= 0 && t <= 1) col.rgb = col.rgb * t + vfc.rgb * (1 - t);
    }
    // the rays and the lights' glow in the fog, coloured and faded already
    if (fogp.y > 0) col.rgb += RaysAt(px, d);
    return col;
}
)";

const std::string kCheckHlsl = std::string(kCommonHlsl) + kCheckBody;
const std::string kRaysHlsl = std::string(kCommonHlsl) + kRaysBody;
const std::string kCompositeHlsl = std::string(kCommonHlsl) + kCompositeBody;

// inverse of a 4x4 matrix (rows), false when singular. rows: the same for the shaders, taking the stored depth d
// where the inverse takes the clip z/w = 1 - d: in floats, 1 - d and the inverse's large near-plane terms cancelling
// lost most of d (surfaces came back in steps a few pixels wide, so their normals striped). Folded in here in
// doubles, the w row's constant is the small difference itself.
bool Invert(const float m[16], float out[16], float rows[16]) {
    double a[16], inv[16];
    for (int i = 0; i < 16; i++) a[i] = m[i];
    inv[0] = a[5] * a[10] * a[15] - a[5] * a[11] * a[14] - a[9] * a[6] * a[15] + a[9] * a[7] * a[14] +
             a[13] * a[6] * a[11] - a[13] * a[7] * a[10];
    inv[4] = -a[4] * a[10] * a[15] + a[4] * a[11] * a[14] + a[8] * a[6] * a[15] - a[8] * a[7] * a[14] -
             a[12] * a[6] * a[11] + a[12] * a[7] * a[10];
    inv[8] = a[4] * a[9] * a[15] - a[4] * a[11] * a[13] - a[8] * a[5] * a[15] + a[8] * a[7] * a[13] +
             a[12] * a[5] * a[11] - a[12] * a[7] * a[9];
    inv[12] = -a[4] * a[9] * a[14] + a[4] * a[10] * a[13] + a[8] * a[5] * a[14] - a[8] * a[6] * a[13] -
              a[12] * a[5] * a[10] + a[12] * a[6] * a[9];
    inv[1] = -a[1] * a[10] * a[15] + a[1] * a[11] * a[14] + a[9] * a[2] * a[15] - a[9] * a[3] * a[14] -
             a[13] * a[2] * a[11] + a[13] * a[3] * a[10];
    inv[5] = a[0] * a[10] * a[15] - a[0] * a[11] * a[14] - a[8] * a[2] * a[15] + a[8] * a[3] * a[14] +
             a[12] * a[2] * a[11] - a[12] * a[3] * a[10];
    inv[9] = -a[0] * a[9] * a[15] + a[0] * a[11] * a[13] + a[8] * a[1] * a[15] - a[8] * a[3] * a[13] -
             a[12] * a[1] * a[11] + a[12] * a[3] * a[9];
    inv[13] = a[0] * a[9] * a[14] - a[0] * a[10] * a[13] - a[8] * a[1] * a[14] + a[8] * a[2] * a[13] +
              a[12] * a[1] * a[10] - a[12] * a[2] * a[9];
    inv[2] = a[1] * a[6] * a[15] - a[1] * a[7] * a[14] - a[5] * a[2] * a[15] + a[5] * a[3] * a[14] +
             a[13] * a[2] * a[7] - a[13] * a[3] * a[6];
    inv[6] = -a[0] * a[6] * a[15] + a[0] * a[7] * a[14] + a[4] * a[2] * a[15] - a[4] * a[3] * a[14] -
             a[12] * a[2] * a[7] + a[12] * a[3] * a[6];
    inv[10] = a[0] * a[5] * a[15] - a[0] * a[7] * a[13] - a[4] * a[1] * a[15] + a[4] * a[3] * a[13] +
              a[12] * a[1] * a[7] - a[12] * a[3] * a[5];
    inv[14] = -a[0] * a[5] * a[14] + a[0] * a[6] * a[13] + a[4] * a[1] * a[14] - a[4] * a[2] * a[13] -
              a[12] * a[1] * a[6] + a[12] * a[2] * a[5];
    inv[3] = -a[1] * a[6] * a[11] + a[1] * a[7] * a[10] + a[5] * a[2] * a[11] - a[5] * a[3] * a[10] -
             a[9] * a[2] * a[7] + a[9] * a[3] * a[6];
    inv[7] = a[0] * a[6] * a[11] - a[0] * a[7] * a[10] - a[4] * a[2] * a[11] + a[4] * a[3] * a[10] +
             a[8] * a[2] * a[7] - a[8] * a[3] * a[6];
    inv[11] = -a[0] * a[5] * a[11] + a[0] * a[7] * a[9] + a[4] * a[1] * a[11] - a[4] * a[3] * a[9] -
              a[8] * a[1] * a[7] + a[8] * a[3] * a[5];
    inv[15] = a[0] * a[5] * a[10] - a[0] * a[6] * a[9] - a[4] * a[1] * a[10] + a[4] * a[2] * a[9] +
              a[8] * a[1] * a[6] - a[8] * a[2] * a[5];
    double det = a[0] * inv[0] + a[1] * inv[4] + a[2] * inv[8] + a[3] * inv[12];
    if (!(std::fabs(det) > 1e-30)) return false;
    for (int i = 0; i < 16; i++) out[i] = float(inv[i] / det);
    for (int i = 0; i < 4; i++) {
        rows[i * 4] = out[i * 4];
        rows[i * 4 + 1] = out[i * 4 + 1];
        rows[i * 4 + 2] = float(-inv[i * 4 + 2] / det);
        rows[i * 4 + 3] = float((inv[i * 4 + 3] + inv[i * 4 + 2]) / det);
    }
    return true;
}

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void Rgb(uint32_t c, float out[3]) {
    out[0] = float((c >> 16) & 0xFF) / 255.0f;
    out[1] = float((c >> 8) & 0xFF) / 255.0f;
    out[2] = float(c & 0xFF) / 255.0f;
}

// ---- lighting.toml ----

std::mutex g_mutex;  // guards the file's values, the live values and the view angles
Params g_default;
std::map<std::string, Params> g_levels;
bool g_live_set = false;
Params g_live;
std::string g_live_level;
fs::file_time_type g_stamp{};
fs::path g_path;
int64_t g_checked_ms = -100000;
float g_view_yaw = 0, g_view_pitch = 0;
bool g_view_known = false;

fs::path ResourceDir() {
    std::error_code ec;
    fs::path p = app::ExeDir();
    for (int i = 0; i <= 5 && !p.empty(); i++, p = p.parent_path()) {
        if (fs::is_directory(p / "resources", ec)) return p / "resources";
        if (p == p.parent_path()) break;
    }
    return {};
}

const char* kHeader = R"(# Atmosphere per level (docs/lighting.md): god rays and fog, drawn while atmosphere = true in settings.toml.
# [default] applies to every level; a [level."<mission>_<level>"] table (the data\<mission>\<mission>_<level> folder)
# takes the place of any of its keys for that level. The dev build's editor (F2) writes a level's table.
#   sun_yaw, sun_pitch  degrees: where the sun is (yaw from +x toward +y, pitch above the horizon)
#   sun_colour          RRGGBB, the rays' colour
#   rays                god ray strength, 0 none
#   rays_length         how far toward the sun each pixel looks, of the way there (0.1 to 1)
#   rays_decay          each step's weight of the last (0.8 to 1): lower keeps the rays nearer what shines
#   rays_threshold      sky brightness (0 to 1) that shines
#   rays_reach          degrees between the view and the sun where the rays are gone (fading over the last 30);
#                       180 keeps them always
#   rays_air            units of air in front of a surface for about two thirds of the rays on it: a wall close by
#                       takes few (they streaked over near things as you walked), the distance and the sky all
#   sun_glow            a bright disc at the sun added to what shines, for skies with no sun drawn (0 none)
#   sun_size            its radius, of the screen height
#   fog                 fog density, per 100 units past fog_start (0 none)
#   fog_start           units from the eye where the fog starts
#   fog_colour          RRGGBB
#   lights              strength of the game's own lights (explosions, muzzle flashes, fires) on the world, drawn
#                       while dynamic_lights = true in settings.toml (0 none)
#   lights_range        times each light's own radius
#   ao                  ambient occlusion strength: corners, creases and the ground under things darkened, drawn
#                       while ssao = true in settings.toml (0 none)
#   ao_radius           units (metres) around each point that shade it
#   ao_distance         units from the eye where it has faded out, from half that (0 no limit)
#   shadows             contact shadow strength (0 to 1): something on screen between a pixel and a dynamic light
#                       or lamp takes that light away, drawn while contact_shadows = true in settings.toml
#   shadows_length      units from each pixel toward its light that are looked along
#   vfog                volumetric (height) fog: its density a unit at vfog_height, drawn while volumetric_fog =
#                       true in settings.toml (0 none). It hides what is behind it in vfog_colour and glows around
#                       the dynamic lights and lamps (with dynamic_lights on)
#   vfog_height         world height (z) of its base: thicker below it (up to 8 times), thinner above
#   vfog_falloff        how fast it thins above the base, a unit of height (0: the same at every height)
#   vfog_colour         RRGGBB
#   vfog_glow           how bright the lights glow in it (0 none)
#   vfog_forward        how much more the glow shows looking toward a light (0 the same all round, to 0.95)
#   vfog_water          world height (z) of the level's water: no fog under it (-100000, the default: no water)
#   lamps               lights of our own that stay put, drawn with the dynamic lights (scaled by lights too):
#                       { place = [x, y, z], colour = "RRGGBB", radius = units, strength = 1, flicker = 0 to 1 }
#                       (flicker 0 steady, 1 a flame's); placed with the editor (L at the crosshair)
)";

void ReadParams(const toml::table& t, Params& p) {
    auto f = [&](const char* key, float& v) {
        if (auto x = t[key].value<double>()) v = float(*x);
    };
    auto colour = [&](const char* key, uint32_t& v) {
        if (auto x = t[key].value<std::string>()) v = uint32_t(std::strtoul(x->c_str(), nullptr, 16)) & 0xFFFFFF;
    };
    f("sun_yaw", p.sun_yaw);
    f("sun_pitch", p.sun_pitch);
    colour("sun_colour", p.sun_colour);
    f("rays", p.rays);
    f("rays_length", p.rays_length);
    f("rays_decay", p.rays_decay);
    f("rays_threshold", p.rays_threshold);
    f("rays_reach", p.rays_reach);
    f("rays_air", p.rays_air);
    f("sun_glow", p.sun_glow);
    f("sun_size", p.sun_size);
    f("fog", p.fog);
    f("fog_start", p.fog_start);
    colour("fog_colour", p.fog_colour);
    f("lights", p.lights);
    f("lights_range", p.lights_range);
    f("ao", p.ao);
    f("ao_radius", p.ao_radius);
    f("ao_distance", p.ao_distance);
    f("shadows", p.shadows);
    f("shadows_length", p.shadows_length);
    f("vfog", p.vfog);
    f("vfog_height", p.vfog_height);
    f("vfog_falloff", p.vfog_falloff);
    colour("vfog_colour", p.vfog_colour);
    f("vfog_glow", p.vfog_glow);
    f("vfog_forward", p.vfog_forward);
    f("vfog_water", p.vfog_water);
    if (const toml::array* a = t["lamps"].as_array()) {
        p.lamps.clear();
        for (const toml::node& n : *a) {
            const toml::table* lt = n.as_table();
            if (!lt) continue;
            Lamp l;
            const toml::array* place = (*lt)["place"].as_array();
            if (!place || place->size() != 3) continue;
            bool ok = true;
            for (size_t i = 0; i < 3; i++) {
                auto v = (*place)[i].value<double>();
                ok = ok && v && std::isfinite(*v);
                if (v) l.place[i] = float(*v);
            }
            if (!ok) continue;
            if (auto x = (*lt)["colour"].value<std::string>()) l.colour = uint32_t(std::strtoul(x->c_str(), nullptr, 16)) & 0xFFFFFF;
            if (auto x = (*lt)["radius"].value<double>()) l.radius = std::clamp(float(*x), 0.1f, 100.0f);
            if (auto x = (*lt)["strength"].value<double>()) l.strength = std::clamp(float(*x), 0.0f, 16.0f);
            if (auto x = (*lt)["flicker"].value<double>()) l.flicker = std::clamp(float(*x), 0.0f, 1.0f);
            p.lamps.push_back(l);
        }
    }
}

std::string WriteParams(const Params& p) {
    char b[1024];
    std::snprintf(b, sizeof(b),
                  "sun_yaw = %.1f\nsun_pitch = %.1f\nsun_colour = \"%06X\"\nrays = %.3g\nrays_length = %.3g\n"
                  "rays_decay = %.4g\nrays_threshold = %.3g\nrays_reach = %.0f\nrays_air = %.3g\nsun_glow = %.3g\nsun_size = %.3g\nfog = %.3g\n"
                  "fog_start = %.3g\nfog_colour = \"%06X\"\nlights = %.3g\nlights_range = %.3g\nao = %.3g\nao_radius = %.3g\nao_distance = %.3g\n"
                  "shadows = %.3g\nshadows_length = %.3g\nvfog = %.3g\nvfog_height = %.2f\nvfog_falloff = %.3g\n"
                  "vfog_colour = \"%06X\"\nvfog_glow = %.3g\nvfog_forward = %.3g\nvfog_water = %.2f\n",
                  p.sun_yaw, p.sun_pitch, p.sun_colour, p.rays, p.rays_length, p.rays_decay, p.rays_threshold,
                  p.rays_reach, p.rays_air, p.sun_glow, p.sun_size, p.fog, p.fog_start, p.fog_colour, p.lights, p.lights_range, p.ao,
                  p.ao_radius, p.ao_distance, p.shadows, p.shadows_length, p.vfog, p.vfog_height, p.vfog_falloff, p.vfog_colour,
                  p.vfog_glow, p.vfog_forward, p.vfog_water);
    std::string text = b;
    if (!p.lamps.empty()) {
        text += "lamps = [\n";
        for (const Lamp& l : p.lamps) {
            std::snprintf(b, sizeof(b),
                          "  { place = [%.2f, %.2f, %.2f], colour = \"%06X\", radius = %.3g, strength = %.3g, flicker = %.3g },\n",
                          l.place[0], l.place[1], l.place[2], l.colour, l.radius, l.strength, l.flicker);
            text += b;
        }
        text += "]\n";
    }
    return text;
}

// g_mutex held
bool WriteFile() {
    if (g_path.empty()) return false;
    std::string text = std::string(kHeader) + "\n[default]\n" + WriteParams(g_default);
    for (const auto& [level, p] : g_levels) text += "\n[level.\"" + level + "\"]\n" + WriteParams(p);
    fs::path tmp = g_path;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary);
        if (!(out << text)) return false;
    }
    std::error_code ec;
    fs::rename(tmp, g_path, ec);
    if (ec) return false;
    g_stamp = fs::last_write_time(g_path, ec);
    return true;
}

// at most once a second: lighting.toml read again when it changed (made with the defaults when missing)
void CheckFile() {
    int64_t now = NowMs();
    std::lock_guard lock(g_mutex);
    if (now - g_checked_ms < 1000) return;
    g_checked_ms = now;
    if (g_path.empty()) {
        fs::path dir = ResourceDir();
        if (dir.empty()) return;
        g_path = dir / "lighting.toml";
    }
    std::error_code ec;
    if (!fs::exists(g_path, ec)) {
        if (WriteFile()) LOGR("lighting: wrote %s with the defaults", g_path.string().c_str());
        return;
    }
    auto stamp = fs::last_write_time(g_path, ec);
    if (ec || stamp == g_stamp) return;
    g_stamp = stamp;
    try {
        toml::table t = toml::parse_file(g_path.string());
        Params def;
        if (const toml::table* d = t["default"].as_table()) ReadParams(*d, def);
        std::map<std::string, Params> levels;
        if (const toml::table* l = t["level"].as_table()) {
            for (const auto& [key, node] : *l) {
                Params p = def;
                if (const toml::table* lt = node.as_table()) ReadParams(*lt, p);
                levels[std::string(key.str())] = p;
            }
        }
        g_default = def;
        g_levels = std::move(levels);
        LOGR("lighting: read %s, %zu levels", g_path.string().c_str(), g_levels.size());
    } catch (const toml::parse_error& e) {
        LOGR("lighting: %s: %s (line %u); keeping the last values", g_path.filename().string().c_str(),
             std::string(e.description()).c_str(), unsigned(e.source().begin.line));
    }
}

// g_mutex held
Params ParamsFor(const std::string& level) {
    if (g_live_set && level == g_live_level) return g_live;
    auto it = g_levels.find(level);
    return it != g_levels.end() ? it->second : g_default;
}

// ---- the frame (render thread only) ----

// one of the game's lights, as the game thread copied it
struct GameLight {
    float place[3];
    float radius;
    float colour[3];  // 0..1 a channel at intensity 1
};
std::mutex g_lights_mutex;
std::vector<GameLight> g_game_lights;  // the latest gameplay frame's, under g_lights_mutex
std::vector<GameLight> g_draw_lights;  // render thread: the frame's

struct Frame {
    int view = kOff;          // g_check_view as of the frame's start
    bool atmosphere = false;  // rays, fog or lights to draw this frame
    bool lights = false;      // the game's lights wanted this frame
    bool shadows = false;     // contact shadows on them
    Params params;
    bool in_play = false;   // as of the frame's start
    bool track = false;     // the view x projection wanted by another pass (smaa::TracksView), in play
    bool world = false;     // a world draw was seen
    bool done = false;      // the frame's pass ran, or its chance went by
    bool ran = false;
    gpu::Target* rt = nullptr;  // the world's targets, as its last draw bound them
    gpu::Target* ds = nullptr;
    uint32_t zmode = 0;
    uint32_t world_draws = 0;
    struct Candidate {
        float m[16];
        uint32_t n;
    } cand[kCandidates];
    int cands = 0;
};
Frame g_frame;
uint32_t g_passes = 0;
int64_t g_log_ms = 0;
std::atomic<uint64_t> g_stats{0};  // world_draws | matched << 24 | ran << 48 (packed for one store)
std::atomic<uint32_t> g_stat_passes{0};
std::atomic<uint32_t> g_stat_lights{0};
std::atomic<uint32_t> g_stat_culled{0};
uint32_t g_lights_drawn = 0;
uint32_t g_lights_culled = 0;  // the frame's lights left out as outside the view

// a half-size texture of ours (the rays, the shadows) and its target view
struct RaysTexture {
    ComPtr<ID3D12Resource> res;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    ComPtr<ID3D12DescriptorHeap> heap;
    uint32_t w = 0, h = 0;
};
RaysTexture g_rays;
RaysTexture g_shadow;
RaysTexture g_sky;

bool EnsureTexture(gpu::Context& c, RaysTexture& r, DXGI_FORMAT format, const char* name, uint32_t w, uint32_t h) {
    if (r.res && r.w == w && r.h == h) return true;
    if (r.res) c.Release(std::move(r.res));
    r.res.Reset();
    ID3D12Device* dev = c.Device();
    if (!r.heap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 1;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&r.heap)))) return false;
    }
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = format;
    td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = format;
    r.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, r.state, &cv, IID_PPV_ARGS(&r.res)))) {
        LOGR("lighting: could not make the %ux%u %s texture", w, h, name);
        return false;
    }
    dev->CreateRenderTargetView(r.res.Get(), nullptr, r.heap->GetCPUDescriptorHandleForHeapStart());
    r.w = w;
    r.h = h;
    return true;
}
bool EnsureRays(gpu::Context& c, uint32_t w, uint32_t h) { return EnsureTexture(c, g_rays, kRaysFormat, "rays", w, h); }

void Count(const gpu::State& s) {
    float m[16];
    for (int r = 0; r < 4; r++) std::memcpy(m + r * 4, s.vsc[kC0 + r].data(), 16);
    if (!(m[12] != 0 || m[13] != 0 || m[14] != 0 || m[15] != 0)) return;  // no w row: not a clip transform
    Frame& f = g_frame;
    f.world_draws++;
    for (int i = 0; i < f.cands; i++) {
        if (!std::memcmp(f.cand[i].m, m, sizeof(m))) {
            f.cand[i].n++;
            return;
        }
    }
    if (f.cands < kCandidates) {
        std::memcpy(f.cand[f.cands].m, m, sizeof(m));
        f.cand[f.cands++].n = 1;
    }
}


const Frame::Candidate* Chosen() {
    const Frame::Candidate* best = nullptr;
    for (int i = 0; i < g_frame.cands; i++)
        if (!best || g_frame.cand[i].n > best->n) best = &g_frame.cand[i];
    return best;
}

// now and then while a check view is on: how well the draws agree, and the chosen matrix against the main camera's
// (a moment apart: the camera is the game thread's latest)
void Report(const Frame::Candidate& c) {
    int64_t now = NowMs();
    if (now - g_log_ms < 5000) return;
    g_log_ms = now;
    float diff = 0;
    for (int r = 0; r < 4; r++)
        for (int k = 0; k < 4; k++)
            diff = std::max(diff, std::fabs(c.m[r * 4 + k] - kernel::G<float>(kMainCamera + 0x100 + (k * 4 + r) * 4)));
    LOGR("lighting: view x projection from %u of %u world draws (%d kinds), z mode %u, main camera differs by %.4g",
         c.n, g_frame.world_draws, g_frame.cands, g_frame.zmode, diff);
}

// the view's direction (the w row is the eye's forward axis) kept for the editor
void KeepView(const float m[16]) {
    float x = m[12], y = m[13], z = m[14];
    float len = std::sqrt(x * x + y * y + z * z);
    if (!(len > 0)) return;
    std::lock_guard lock(g_mutex);
    g_view_yaw = std::atan2(y, x) * 180.0f / kPi;
    g_view_pitch = std::asin(std::clamp(z / len, -1.0f, 1.0f)) * 180.0f / kPi;
    g_view_known = true;
}

// where the rays come from on the frame (0..1, may be off it) and how much of them to show. A sun far off the frame
// or behind the view is put at kSunMaxOff from the middle in its direction, so the rays keep coming from its side;
// they fade over the last 30 degrees before rays_reach (180: never).
constexpr float kSunMaxOff = 1.5f;
bool SunOnScreen(const float m[16], const Params& p, float uv[2], float& fade) {
    float yaw = p.sun_yaw * kPi / 180.0f, pitch = p.sun_pitch * kPi / 180.0f;
    float d[3] = {std::cos(pitch) * std::cos(yaw), std::cos(pitch) * std::sin(yaw), std::sin(pitch)};
    float clip[4];
    for (int r = 0; r < 4; r++) clip[r] = m[r * 4] * d[0] + m[r * 4 + 1] * d[1] + m[r * 4 + 2] * d[2];
    float fwd = std::sqrt(m[12] * m[12] + m[13] * m[13] + m[14] * m[14]);
    if (!(fwd > 0)) return false;
    float facing = std::clamp(clip[3] / fwd, -1.0f, 1.0f);  // cos of the angle between the view and the sun
    float angle = std::acos(facing) * 180.0f / kPi;
    float reach = std::clamp(p.rays_reach, 30.0f, 180.0f);
    fade = reach >= 180.0f ? 1.0f : std::clamp((reach - angle) / 30.0f, 0.0f, 1.0f);
    if (fade <= 0) return false;
    // its offset from the middle: projected while in front, else (or when too far) only its direction
    float ox = clip[0] * 0.5f, oy = -clip[1] * 0.5f;
    float len = std::sqrt(ox * ox + oy * oy);
    if (clip[3] > 1e-4f && len < kSunMaxOff * clip[3]) {
        ox /= clip[3];
        oy /= clip[3];
    } else if (len > 1e-6f) {
        ox *= kSunMaxOff / len;
        oy *= kSunMaxOff / len;
    } else {  // straight behind: from above
        ox = 0;
        oy = -kSunMaxOff;
    }
    uv[0] = 0.5f + ox;
    uv[1] = 0.5f + oy;
    return true;
}

// the height fog for the shaders: density a unit at its base height, how fast it thins above it, the base height
void FogConstants(const Params& p, float* k) {
    k[0] = std::max(p.vfog, 0.0f);
    k[1] = std::clamp(p.vfog_falloff, 0.0f, 10.0f);
    k[2] = p.vfog_height;
}

// the lights for a shader: each one's place and radius, then its colour; the floats written
uint32_t LightConstants(const std::vector<std::pair<float, const GameLight*>>& nearest, float range, float* k) {
    for (size_t i = 0; i < nearest.size(); i++) {
        const GameLight& l = *nearest[i].second;
        float* o = k + i * 8;
        std::memcpy(o, l.place, 12);
        o[3] = l.radius * range;
        std::memcpy(o + 4, l.colour, 12);
    }
    return uint32_t(nearest.size() * 8);
}

void Atmosphere(gpu::Context& c, const float vp[16], const float inv[16], const float rows[16], ID3D12Resource* scene) {
    Frame& f = g_frame;
    const Params& p = f.params;
    gpu::Target& rt = *f.rt;
    DXGI_FORMAT dfmt = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    // the lights nearest the eye, at most kMaxLights
    float eye[3] = {0, 0, 0};
    if (std::fabs(inv[14]) > 1e-12f)
        for (int i = 0; i < 3; i++) eye[i] = inv[i * 4 + 2] / inv[14];
    float range = std::clamp(p.lights_range, 0.0f, 8.0f);
    std::vector<std::pair<float, const GameLight*>> nearest;
    // lights close together merged into one: their colours summed, placed at their colour-weighted middle, the
    // largest radius. Many small lights then don't fight over the limit (which ones made the cut changed each frame:
    // flicker), and the pass loops over fewer.
    std::vector<GameLight> merged;
    if (f.lights && p.lights > 0 && range > 0) {
        std::vector<float> weight;
        for (const GameLight& l : g_draw_lights) {
            float w = l.colour[0] + l.colour[1] + l.colour[2];
            size_t j = 0;
            for (; j < merged.size(); j++) {
                float d2 = 0;
                for (int i = 0; i < 3; i++) d2 += (l.place[i] - merged[j].place[i]) * (l.place[i] - merged[j].place[i]);
                if (d2 < kMergeDistance * kMergeDistance) break;
            }
            if (j == merged.size()) {
                merged.push_back(l);
                weight.push_back(w);
                continue;
            }
            GameLight& m = merged[j];
            float total = weight[j] + w;
            if (total > 0)
                for (int i = 0; i < 3; i++) m.place[i] = (m.place[i] * weight[j] + l.place[i] * w) / total;
            for (int i = 0; i < 3; i++) m.colour[i] += l.colour[i];
            m.radius = std::max(m.radius, l.radius);
            weight[j] = total;
        }
    }
    if (!merged.empty()) {
        // the view's four side planes (w +- x, w +- y >= 0, which also keeps what is behind the eye out): a light
        // whose radius reaches none of the view lights nothing seen and has no glow seen, so it doesn't take one of
        // the 64 places or the shaders' time
        float planes[4][4];
        for (int i = 0; i < 4; i++) {
            float sign = (i & 1) ? -1.0f : 1.0f;
            const float* row = vp + (i < 2 ? 0 : 4);
            for (int k = 0; k < 4; k++) planes[i][k] = vp[12 + k] + sign * row[k];
        }
        for (const GameLight& l : merged) {
            bool seen = true;
            for (int i = 0; i < 4 && seen; i++) {
                float n = std::sqrt(planes[i][0] * planes[i][0] + planes[i][1] * planes[i][1] + planes[i][2] * planes[i][2]);
                if (!(n > 1e-12f)) continue;
                float dist = (planes[i][0] * l.place[0] + planes[i][1] * l.place[1] + planes[i][2] * l.place[2] +
                              planes[i][3]) / n;
                seen = dist >= -l.radius * range;
            }
            if (!seen) {
                g_lights_culled++;
                continue;
            }
            float d2 = 0;
            for (int i = 0; i < 3; i++) d2 += (l.place[i] - eye[i]) * (l.place[i] - eye[i]);
            nearest.push_back({d2, &l});
        }
        std::sort(nearest.begin(), nearest.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        if (nearest.size() > size_t(kMaxLights)) nearest.resize(kMaxLights);
    }
    g_lights_drawn = uint32_t(nearest.size());
    float sun_uv[2] = {0.5f, 0.5f}, fade = 0;
    bool rays = p.rays > 0 && SunOnScreen(vp, p, sun_uv, fade);
    bool ao = p.ao > 0 && p.ao_radius > 0;
    bool vfog = p.vfog > 0;
    bool glow = vfog && p.vfog_glow > 0 && !nearest.empty();
    if ((rays || ao || glow) && EnsureRays(c, std::max(1u, rt.w / 2), std::max(1u, rt.h / 2))) {
        c.Transition(g_rays.res.Get(), g_rays.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        float k[56 + kMaxLights * 8] = {sun_uv[0], sun_uv[1], fade, float(rt.w) / float(rt.h),
                       std::clamp(p.rays_length, 0.05f, 1.0f), std::clamp(p.rays_decay, 0.5f, 1.0f),
                       std::clamp(p.rays_threshold, 0.0f, 0.99f), std::max(p.sun_glow, 0.0f),
                       float(rt.w), float(rt.h), std::max(p.sun_size, 0.001f), rays ? 1.0f : 0.0f};
        std::memcpy(k + 12, rows, 16 * sizeof(float));
        std::memcpy(k + 28, vp, 4 * sizeof(float));
        std::memcpy(k + 32, vp + 12, 4 * sizeof(float));
        k[36] = std::clamp(p.ao, 0.0f, 4.0f);
        k[37] = std::clamp(p.ao_radius, 0.05f, 8.0f);
        k[38] = float(rt.h) * kAoMostAcross;
        k[39] = ao ? 1.0f : 0.0f;
        Rgb(p.sun_colour, k + 40);
        for (int i = 0; i < 3; i++) k[40 + i] *= p.rays;
        FogConstants(p, k + 44);
        k[47] = std::max(p.vfog_glow, 0.0f) * std::max(p.lights, 0.0f);
        k[48] = std::clamp(p.vfog_forward, 0.0f, 0.95f);
        k[49] = glow ? float(nearest.size()) : 0.0f;
        k[50] = kFogSky;
        k[51] = glow ? 1.0f : 0.0f;
        k[52] = std::clamp(p.rays_air, 0.1f, 1000.0f);
        k[53] = p.vfog_water;
        uint32_t floats = 56;
        if (glow) floats += LightConstants(nearest, range, k + 56);
        // the sky for the rays' steps, tested once a half-size texel
        bool sky = rays && EnsureTexture(c, g_sky, kRaysFormat, "sky", g_rays.w, g_rays.h);
        ID3D12Resource* src[4] = {f.ds->res.Get(), scene, nullptr, nullptr};
        DXGI_FORMAT fmt[4] = {dfmt, rt.fmt, kRaysFormat, DXGI_FORMAT_UNKNOWN};
        if (sky) {
            c.Transition(g_sky.res.Get(), g_sky.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
            c.Pass(kRaysHlsl.c_str(), "sky", kRaysFormat, g_sky.heap->GetCPUDescriptorHandleForHeapStart(), g_sky.w,
                   g_sky.h, src, fmt, k, -1.0f, floats);
            c.Transition(g_sky.res.Get(), g_sky.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            src[2] = g_sky.res.Get();
            g_passes++;
        } else {
            k[11] = 0;  // no rays without it
        }
        c.Pass(kRaysHlsl.c_str(), "rays", kRaysFormat, g_rays.heap->GetCPUDescriptorHandleForHeapStart(), g_rays.w,
               g_rays.h, src, fmt, k, -1.0f, floats);
        c.Transition(g_rays.res.Get(), g_rays.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        g_passes++;
    } else {
        rays = ao = glow = false;
    }
    if (!rays && !ao && !glow && !(p.fog > 0) && !vfog && nearest.empty()) return;
    float k[60 + kMaxLights * 8] = {};
    std::memcpy(k, rows, 16 * sizeof(float));
    k[16] = p.vfog_water;
    k[17] = float(rt.w);
    k[18] = float(rt.h);
    Rgb(p.fog_colour, k + 24);
    k[27] = std::max(p.fog, 0.0f) / 100.0f;
    k[28] = p.fog_start;
    k[20] = std::max(p.ao_distance, 0.0f);
    k[29] = rays || glow ? 1.0f : 0.0f;
    k[30] = ao ? 1.0f : 0.0f;
    k[31] = ao && f.view == kOcclusion ? 1.0f : 0.0f;
    k[32] = float(nearest.size());
    k[33] = std::max(p.lights, 0.0f);
    k[34] = kLightLift;
    std::memcpy(k + 36, vp, 8 * sizeof(float));  // the x and y rows
    std::memcpy(k + 44, vp + 12, 4 * sizeof(float));  // the w row
    bool shadows = f.shadows && p.shadows > 0 && p.shadows_length > 0;
    k[48] = shadows ? std::clamp(p.shadows, 0.0f, 1.0f) : 0.0f;
    k[49] = std::clamp(p.shadows_length, 0.1f, 20.0f);
    k[50] = kShadowThickness;
    FogConstants(p, k + 52);
    Rgb(p.vfog_colour, k + 56);
    k[59] = vfog ? 1.0f : 0.0f;
    k[55] = kFogSky;
    uint32_t floats = 60 + LightConstants(nearest, range, k + 60);
    // the contact shadows at half size (16 steps a light are the lights' main cost), then smoothed in the composite
    bool half_shadows = shadows && !nearest.empty() &&
                        EnsureTexture(c, g_shadow, kShadowFormat, "shadow", std::max(1u, rt.w / 2), std::max(1u, rt.h / 2));
    if (half_shadows) {
        c.Transition(g_shadow.res.Get(), g_shadow.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12Resource* src[4] = {f.ds->res.Get(), scene, nullptr, nullptr};
        DXGI_FORMAT fmt[4] = {dfmt, rt.fmt, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
        c.Pass(kCompositeHlsl.c_str(), "shadows", kShadowFormat, g_shadow.heap->GetCPUDescriptorHandleForHeapStart(),
               g_shadow.w, g_shadow.h, src, fmt, k, -1.0f, floats);
        c.Transition(g_shadow.res.Get(), g_shadow.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        g_passes++;
        k[51] = 1.0f;
    }
    c.Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* src[4] = {f.ds->res.Get(), scene, rays || ao || glow ? g_rays.res.Get() : nullptr,
                              half_shadows ? g_shadow.res.Get() : nullptr};
    DXGI_FORMAT fmt[4] = {dfmt, rt.fmt, kRaysFormat, kShadowFormat};
    c.Pass(kCompositeHlsl.c_str(), "composite", rt.fmt, c.View(rt), rt.w, rt.h, src, fmt, k, -1.0f, floats);
    g_passes++;
    f.ran = true;
}

void Run(gpu::Context& c) {
    Frame& f = g_frame;
    f.done = true;
    const Frame::Candidate* vp = Chosen();
    if (!vp || !f.rt || !f.ds) return;
    KeepView(vp->m);
    static bool told_w = false, told_size = false;
    if (f.zmode == kZUseW) {
        if (!told_w) LOGR("lighting: the world uses a w buffer, not decoded yet");
        told_w = true;
        return;
    }
    if (f.ds->w != f.rt->w || f.ds->h != f.rt->h) {
        if (!told_size) LOGR("lighting: depth %ux%u and colour %ux%u differ", f.ds->w, f.ds->h, f.rt->w, f.rt->h);
        told_size = true;
        return;
    }
    float inv[16], rows[16];
    if (!Invert(vp->m, inv, rows)) return;
    if (f.view != kOff) Report(*vp);
    ID3D12Resource* scene = c.Feedback(*f.rt);
    if (!scene) return;
    c.Transition(f.ds->res.Get(), f.ds->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (f.view != kOff && f.view != kOcclusion) {
        float p[20] = {};
        std::memcpy(p, rows, sizeof(rows));
        p[16] = float(f.view);
        p[17] = float(f.rt->w);
        p[18] = float(f.rt->h);
        c.Transition(f.rt->res.Get(), f.rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12Resource* src[4] = {f.ds->res.Get(), scene, nullptr, nullptr};
        DXGI_FORMAT fmt[4] = {DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, f.rt->fmt, DXGI_FORMAT_UNKNOWN,
                              DXGI_FORMAT_UNKNOWN};
        c.Pass(kCheckHlsl.c_str(), "check", f.rt->fmt, c.View(*f.rt), f.rt->w, f.rt->h, src, fmt, p, -1.0f, 20);
        f.ran = true;
        g_passes++;
    } else {
        Atmosphere(c, vp->m, inv, rows, scene);
    }
    // the frame's target back as the draws leave it (a pass that did nothing left it a copy source)
    c.Transition(f.rt->res.Get(), f.rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.Unbind();
}

}  // namespace

const char* CheckViewName(int view) {
    switch (view) {
        case kGrid: return "world grid";
        case kNormals: return "normals";
        case kDepth: return "distance";
        case kOcclusion: return "occlusion";
        default: return "off";
    }
}

std::string Level() {
    if (!kernel::g_base) return {};
    uint32_t m = kernel::G<uint32_t>(kMission), l = kernel::G<uint32_t>(kLevelNumber);
    if (m < 1 || m > 20 || l < 1 || l > 20) return {};
    return std::to_string(m) + "_" + std::to_string(l);
}

Params LevelParams() {
    std::string level = Level();
    std::lock_guard lock(g_mutex);
    return ParamsFor(level);
}

void SetLive(const Params* p) {
    std::string level = Level();
    std::lock_guard lock(g_mutex);
    g_live_set = p != nullptr;
    if (p) g_live = *p;
    g_live_level = level;
}

bool SaveLevel(const Params& p) {
    std::string level = Level();
    if (level.empty()) return false;
    CheckFile();  // the file's latest first, so a hand edit to another level is kept
    std::lock_guard lock(g_mutex);
    g_levels[level] = p;
    bool ok = WriteFile();
    LOGR("lighting: level %s %s %s", level.c_str(), ok ? "saved to" : "could not be saved to",
         g_path.string().c_str());
    return ok;
}

bool ViewAngles(float& yaw, float& pitch) {
    std::lock_guard lock(g_mutex);
    yaw = g_view_yaw;
    pitch = g_view_pitch;
    return g_view_known;
}

bool Bound(gpu::Context& c, const gpu::State& s, gpu::Target* rt, gpu::Target* ds, bool pretransformed) {
    Frame& f = g_frame;
    if (f.done || !(f.in_play || f.track) || !rt) return false;
    uint32_t gw, gh;
    c.GuestSize(gw, gh);
    if (rt->gw != gw || rt->gh != gh) return false;
    bool depth = s.rs[gpu::kRsZEnable] && s.simple[gpu::kMZFunc >> 2] != kZAlways;
    if (!pretransformed && depth && ds) {
        f.world = true;
        f.rt = rt;
        f.ds = ds;
        f.zmode = s.rs[gpu::kRsZEnable];
        if (s.vs_handle & 1) Count(s);
        return false;
    }
    // the HUD with no weapon clear before it (a cutscene)
    if (pretransformed && !depth && f.world && f.in_play) {
        Run(c);
        return true;
    }
    return false;
}

void Clearing(gpu::Context& c, const gpu::State& s, uint32_t flags) {
    Frame& f = g_frame;
    if (f.done || !f.in_play || !f.world || !f.ds) return;
    // the depth alone, of the world's depth buffer: the first-person weapon is next
    // (a target keeps its surface's virtual address, the state the physical one)
    if ((flags & kClearZ) && !(flags & kClearTarget) && mem::VirtualFromPhysical(s.zs.data) == f.ds->data) Run(c);
}

void Reset(gpu::Context& c) {
    for (RaysTexture* t : {&g_rays, &g_shadow, &g_sky}) {
        if (t->res) c.Release(std::move(t->res));
        t->res.Reset();
        t->w = t->h = 0;
    }
}

void FrameDone() {
    Frame& f = g_frame;
    const Frame::Candidate* vp = Chosen();
    uint64_t packed = uint64_t(std::min<uint32_t>(f.world_draws, 0xFFFFFF)) |
                      uint64_t(std::min<uint32_t>(vp ? vp->n : 0, 0xFFFFFF)) << 24 | uint64_t(f.ran) << 48;
    g_stats.store(packed, std::memory_order_relaxed);
    g_stat_passes.store(g_passes, std::memory_order_relaxed);
    g_stat_lights.store(g_lights_drawn, std::memory_order_relaxed);
    g_lights_drawn = 0;
    g_stat_culled.store(g_lights_culled, std::memory_order_relaxed);
    g_lights_culled = 0;
    int view = std::atomic_ref<int>(g_check_view).load(std::memory_order_relaxed);
    bool editing = std::atomic_ref<bool>(g_editing).load(std::memory_order_relaxed);
    bool atmosphere = std::atomic_ref<bool>(g_atmosphere).load(std::memory_order_relaxed) || editing;
    bool lights = std::atomic_ref<bool>(g_lights).load(std::memory_order_relaxed) || editing;
    bool ssao = std::atomic_ref<bool>(g_ssao).load(std::memory_order_relaxed) || editing;
    bool shadows = std::atomic_ref<bool>(g_shadows).load(std::memory_order_relaxed) || editing;
    bool vfog = std::atomic_ref<bool>(g_vfog).load(std::memory_order_relaxed) || editing;
    f = Frame{};
    f.shadows = shadows;
    f.view = view;
    g_draw_lights.clear();
    if ((atmosphere || lights || ssao || vfog) && view == kOff) {
        CheckFile();
        Params p = LevelParams();
        if (!atmosphere) p.rays = p.fog = 0;
        if (!ssao) p.ao = 0;
        if (!vfog) p.vfog = 0;
        if (lights) {
            std::lock_guard lock(g_lights_mutex);
            g_draw_lights = g_game_lights;
        }
        f.params = p;
        f.lights = lights && p.lights > 0 && !g_draw_lights.empty();
        f.atmosphere = p.rays > 0 || p.fog > 0 || f.lights || (p.ao > 0 && p.ao_radius > 0) || p.vfog > 0;
    } else if (view == kOcclusion) {
        // the level's occlusion alone, whatever the settings (strength 1 when it has none)
        CheckFile();
        Params p = LevelParams();
        p.rays = p.fog = p.lights = p.vfog = 0;
        if (!(p.ao > 0)) p.ao = 1;
        f.params = p;
        f.atmosphere = true;
    }
    f.in_play = (view != kOff || f.atmosphere) && widescreen::InPlay();
    f.track = smaa::TracksView() && widescreen::InPlay();
}

bool FrameView(float m[16], float rows[16]) {
    const Frame::Candidate* vp = Chosen();
    if (!vp) return false;
    float inv[16];
    if (!Invert(vp->m, inv, rows)) return false;
    std::memcpy(m, vp->m, sizeof(vp->m));
    return true;
}

Stats LastStats() {
    uint64_t p = g_stats.load(std::memory_order_relaxed);
    return {uint32_t(p & 0xFFFFFF), uint32_t((p >> 24) & 0xFFFFFF), g_stat_passes.load(std::memory_order_relaxed),
            ((p >> 48) & 1) != 0, g_stat_lights.load(std::memory_order_relaxed),
            g_stat_culled.load(std::memory_order_relaxed)};
}

namespace {

// our own lights: placed by the game thread, faded over their time
struct OwnLight {
    float place[3];
    float radius;
    float colour[3];
    float age, seconds;
};
std::vector<OwnLight> g_own;
std::vector<uint32_t> g_shots;  // weapons that fired since the last gameplay frame's end
std::vector<std::pair<uint32_t, uint32_t>> g_effects_seen;  // last frame's systems: (system, record)

float F(uint32_t va) { return kernel::G<float>(va); }
uint32_t U(uint32_t va) { return kernel::G<uint32_t>(va); }

void AddOwn(const float place[3], uint32_t colour, float strength, float radius, float seconds) {
    if (g_own.size() >= 64) g_own.erase(g_own.begin());
    OwnLight o{};
    std::memcpy(o.place, place, 12);
    o.radius = radius;
    Rgb(colour, o.colour);
    for (float& c : o.colour) c *= strength;
    o.seconds = seconds;
    g_own.push_back(o);
}

bool IsPlayer(uint32_t soldier) {
    uint32_t n = std::min<uint32_t>(U(kPlayerCount), 4);
    for (uint32_t i = 0; i < n; i++)
        if (U(kPlayers + i * 4) == soldier) return true;
    return false;
}

void MuzzleLights() {
    for (uint32_t weapon : g_shots) {
        uint32_t type = U(weapon + kWeaponType);
        if (type == 33 || type == 34) continue;  // a grenade thrown
        uint32_t owner = U(weapon + kWeaponOwner);
        float place[3];
        bool player = owner && IsPlayer(owner);
        if (player) {
            // the player's view: a little ahead of the eye and below it, where the gun's muzzle is
            for (int i = 0; i < 3; i++)
                place[i] = F(kCameraWorld + 0x30 + i * 4) + F(kCameraWorld + 0x10 + i * 4) * 0.8f -
                           F(kCameraWorld + 0x20 + i * 4) * 0.15f;
        } else if (owner) {
            // a soldier: chest high, a little ahead
            for (int i = 0; i < 3; i++)
                place[i] = F(owner + kSoldierPlace + i * 4) + F(owner + kSoldierMatrix + 0x10 + i * 4) * 0.6f;
            place[2] += 1.3f;
        } else {
            continue;
        }
        bool ok = true;
        for (float v : place) ok = ok && std::isfinite(v) && std::fabs(v) < 100000;
        if (!ok) continue;
#if MOHF_DEV
        static int told[2] = {0, 0};
        if (told[player] < 12) {
            told[player]++;
            float cam[3] = {F(kCameraWorld + 0x30), F(kCameraWorld + 0x34), F(kCameraWorld + 0x38)};
            LOGR("lighting: shot by %08X (%s) weapon %08X type %u: light at %.2f %.2f %.2f; owner place %.2f %.2f %.2f "
                 "rows %.2f %.2f %.2f / %.2f %.2f %.2f / %.2f %.2f %.2f; camera %.2f %.2f %.2f",
                 owner, player ? "player" : "soldier", weapon, type, place[0], place[1], place[2],
                 F(owner + kSoldierPlace), F(owner + kSoldierPlace + 4), F(owner + kSoldierPlace + 8),
                 F(owner + kSoldierMatrix), F(owner + kSoldierMatrix + 4), F(owner + kSoldierMatrix + 8),
                 F(owner + kSoldierMatrix + 0x10), F(owner + kSoldierMatrix + 0x14), F(owner + kSoldierMatrix + 0x18),
                 F(owner + kSoldierMatrix + 0x20), F(owner + kSoldierMatrix + 0x24), F(owner + kSoldierMatrix + 0x28),
                 cam[0], cam[1], cam[2]);
        }
#endif
        AddOwn(place, kMuzzleColour, kMuzzleStrength, player ? kMuzzleRadius : kEnemyMuzzleRadius, kMuzzleSeconds);
    }
    g_shots.clear();
}

std::map<uint32_t, float> g_fire_records;  // record: its flame size, 0 when not a fire (kept while the level runs)
float g_clock = 0;                          // seconds of play, for the fires' flicker

float FireSize(uint32_t record) {
    auto it = g_fire_records.find(record);
    if (it != g_fire_records.end()) return it->second;
    uint8_t r = kernel::G<uint8_t>(record + kRecordColour), g = kernel::G<uint8_t>(record + kRecordColour + 1),
            b = kernel::G<uint8_t>(record + kRecordColour + 2);
    bool fire = F(record + kRecordLife) == 0 && r >= 0xA0 && g >= 0x80 && b + 0x20 <= g;
    float size = 0;
    if (fire) {
        for (int i = 0; i < 4; i++) {
            float v = F(record + kRecordSizes + i * 4);
            if (std::isfinite(v)) size = std::max(size, v);
        }
        size = std::clamp(size, 0.3f, 5.0f);
#if MOHF_DEV
        LOGR("lighting: fire effect %08X (record %08X, colour %02X%02X%02X, size %.2f)", U(record + kRecordId), record,
             r, g, b, size);
#endif
    }
    if (g_fire_records.size() > 4096) g_fire_records.clear();
    g_fire_records[record] = size;
    return size;
}

void EffectLights(std::vector<GameLight>& out) {
    std::vector<std::pair<uint32_t, uint32_t>> now;
    int fires = 0;
    for (const auto& list : kEffectLists) {
        int n = 0;
        for (uint32_t e = U(list.head); e && n < 1024; e = U(e + list.next), n++) {
            uint32_t record = U(e + kEffectRecord);
            if (!record) continue;
            now.push_back({e, record});
            float size = fires < kMaxFires ? FireSize(record) : 0.0f;
            if (size > 0) {
                // a flame: lit while it lives, flickering (two waves a fire, set by where it is); a larger flame
                // reaches further, shines brighter and sits higher
                fires++;
                GameLight g;
                for (int i = 0; i < 3; i++) g.place[i] = F(e + kEffectPlace + i * 4);
                g.place[2] += 0.3f + 0.4f * size;
                float seed = g.place[0] * 0.37f + g.place[1] * 0.71f;
                float k = 0.8f + 0.12f * std::sin(g_clock * 11.0f + seed) + 0.08f * std::sin(g_clock * 23.0f + seed * 2.3f);
                g.radius = 4.0f + 3.0f * size;
                Rgb(kFireColour, g.colour);
                for (float& c : g.colour) c *= (1.0f + 0.5f * size) * k;
                bool ok = true;
                for (float v : g.place) ok = ok && std::isfinite(v) && std::fabs(v) < 100000;
                if (ok) out.push_back(g);
            }
            if (std::find(g_effects_seen.begin(), g_effects_seen.end(), now.back()) != g_effects_seen.end()) continue;
            // new this frame
            uint32_t id = U(record + kRecordId);
            float place[3] = {F(e + kEffectPlace), F(e + kEffectPlace + 4), F(e + kEffectPlace + 8)};
#if MOHF_DEV
            // each id now and then: what the game spawns, to pick the ones that get a light
            static std::map<uint32_t, std::pair<int64_t, uint32_t>> told;  // id: last told, made since
            auto& t = told[id];
            t.second++;
            int64_t ms = NowMs();
            if (ms - t.first > 3000) {
                float cam[3] = {F(kCameraWorld + 0x30), F(kCameraWorld + 0x34), F(kCameraWorld + 0x38)};
                float d = std::sqrt((place[0] - cam[0]) * (place[0] - cam[0]) + (place[1] - cam[1]) * (place[1] - cam[1]) +
                                    (place[2] - cam[2]) * (place[2] - cam[2]));
                LOGR("lighting: effect %08X (%u made) at %.1f %.1f %.1f, %.1f from the eye; colours %06X %06X %06X, "
                     "render %u, life %.2f, particle life %.2f, sizes %.2f %.2f %.2f %.2f %.2f",
                     id, t.second, place[0], place[1], place[2], d, U(record + 0x71) & 0xFFFFFF,
                     U(record + 0x75) & 0xFFFFFF, U(record + 0x7A) & 0xFFFFFF, kernel::G<uint8_t>(record + 0x79),
                     F(record + 0x88), F(record + 0xE0), F(record + 0xCC), F(record + 0xD0), F(record + 0xD4),
                     F(record + 0xD8), F(record + 0xDC));
                t = {ms, 0};
            }
#endif
            for (const EffectLight& l : kEffectLights) {
                if (!l.id || l.id != id) continue;
                float p[3] = {place[0], place[1], place[2] + l.up};
                AddOwn(p, l.colour, l.strength, l.radius, l.seconds);
            }
        }
    }
    g_effects_seen.swap(now);
}

}  // namespace

void Shot(uint32_t weapon) {
    if (!std::atomic_ref<bool>(g_lights).load(std::memory_order_relaxed) &&
        !std::atomic_ref<bool>(g_editing).load(std::memory_order_relaxed))
        return;
    if (g_shots.size() < 64) g_shots.push_back(weapon);
}

namespace {
void OwnLights(std::vector<GameLight>& out) {
    float dt = kernel::G<uint8_t>(kPaused) ? 0.0f : framerate::FaderTicks() / 60.0f;
    g_clock += std::clamp(dt, 0.0f, 0.1f);
    // the level's particle records move with the level
    uint32_t level = U(kMission) << 8 | U(kLevelNumber);
    static uint32_t last_level = 0;
    if (level != last_level) g_fire_records.clear();
    last_level = level;
    MuzzleLights();
    EffectLights(out);
    for (size_t i = 0; i < g_own.size();) {
        OwnLight& o = g_own[i];
        float k = 1.0f - o.age / std::max(o.seconds, 1e-3f);
        if (k <= 0) {
            g_own.erase(g_own.begin() + i);
            continue;
        }
        GameLight g;
        std::memcpy(g.place, o.place, 12);
        g.radius = o.radius;
        for (int c = 0; c < 3; c++) g.colour[c] = o.colour[c] * k;
        out.push_back(g);
        o.age += std::clamp(dt, 0.0f, 0.1f);
        i++;
    }
}
}  // namespace

namespace {
std::atomic<bool> g_aim_wanted{false};
std::mutex g_aim_mutex;
bool g_aim_ready = false, g_aim_hit = false;
float g_aim[3];
constexpr float kAimReach = 100, kAimMiss = 3, kAimLift = 0.25f;

void Aim(X86Context& ctx) {
    float eye[3], fwd[3], end[3], point[3], normal[3];
    Eye(eye, fwd);
    for (int i = 0; i < 3; i++) end[i] = eye[i] + fwd[i] * kAimReach;
    bool hit = blood::WorldPoint(ctx, eye, end, point, normal);
    std::lock_guard lock(g_aim_mutex);
    for (int i = 0; i < 3; i++) g_aim[i] = hit ? point[i] + normal[i] * kAimLift : eye[i] + fwd[i] * kAimMiss;
    g_aim_hit = hit;
    g_aim_ready = true;
}

// the level's lamps, flickering where they flicker; the editor's chosen one pulses
void Lamps(std::vector<GameLight>& out) {
    Params p = LevelParams();
    bool editing = std::atomic_ref<bool>(g_editing).load(std::memory_order_relaxed);
    int selected = editing ? std::atomic_ref<int>(g_lamp_selected).load(std::memory_order_relaxed) : -1;
    for (size_t i = 0; i < p.lamps.size(); i++) {
        const Lamp& l = p.lamps[i];
        GameLight g;
        std::memcpy(g.place, l.place, 12);
        g.radius = l.radius;
        float seed = l.place[0] * 0.37f + l.place[1] * 0.71f;
        float k = l.strength * (1.0f - l.flicker * (0.2f - 0.12f * std::sin(g_clock * 11.0f + seed) -
                                                    0.08f * std::sin(g_clock * 23.0f + seed * 2.3f)));
        if (int(i) == selected) k *= 0.55f + 0.45f * std::sin(g_clock * 9.0f);
        Rgb(l.colour, g.colour);
        for (float& c : g.colour) c *= std::max(k, 0.0f);
        out.push_back(g);
    }
}
}  // namespace

void RequestAim() {
    {
        std::lock_guard lock(g_aim_mutex);
        g_aim_ready = false;
    }
    g_aim_wanted.store(true);
}

bool TakeAim(float place[3], bool& hit) {
    std::lock_guard lock(g_aim_mutex);
    if (!g_aim_ready) return false;
    g_aim_ready = false;
    std::memcpy(place, g_aim, 12);
    hit = g_aim_hit;
    return true;
}

void Eye(float place[3], float forward[3]) {
    for (int i = 0; i < 3; i++) {
        place[i] = kernel::g_base ? F(kCameraWorld + 0x30 + i * 4) : 0.0f;
        forward[i] = kernel::g_base ? F(kCameraWorld + 0x10 + i * 4) : 0.0f;
    }
}

void GameFrame(X86Context& ctx) {
    if (g_aim_wanted.exchange(false) && kernel::g_base) Aim(ctx);
    bool want = std::atomic_ref<bool>(g_lights).load(std::memory_order_relaxed) ||
                std::atomic_ref<bool>(g_editing).load(std::memory_order_relaxed);
    std::vector<GameLight> lights;
    if (want && kernel::g_base) {
        for (uint32_t head : kLightLists) {
            int n = 0;
            for (uint32_t l = kernel::G<uint32_t>(head); l && n < 256; l = kernel::G<uint32_t>(l + kLightNext), n++) {
                GameLight g;
                for (int i = 0; i < 3; i++) {
                    g.place[i] = kernel::G<float>(l + kLightPlace + i * 4);
                    g.colour[i] = kernel::G<float>(l + kLightColour + i * 4) / 255.0f;
                }
                g.radius = kernel::G<float>(l + kLightRadius);
                bool ok = std::isfinite(g.radius) && g.radius > 0 && g.radius < 1000;
                float most = 0;
                for (int i = 0; i < 3; i++) {
                    ok = ok && std::isfinite(g.place[i]) && std::isfinite(g.colour[i]);
                    g.colour[i] = std::clamp(g.colour[i], 0.0f, 8.0f);
                    most = std::max(most, g.colour[i]);
                }
                if (!ok || most <= 0) continue;
#if MOHF_DEV
                // each kind once: what the game gives, to set the scale by
                static std::vector<uint32_t> seen;
                uint32_t t = kernel::G<uint32_t>(l + kLightTemplate);
                if (seen.size() < 64 && std::find(seen.begin(), seen.end(), t) == seen.end()) {
                    seen.push_back(t);
                    LOGR("lighting: game light %08X template %08X at %.2f %.2f %.2f radius %.2f colour %.3f %.3f %.3f "
                         "(of 255: %.1f %.1f %.1f)",
                         l, t, g.place[0], g.place[1], g.place[2], g.radius, g.colour[0], g.colour[1], g.colour[2],
                         g.colour[0] * 255, g.colour[1] * 255, g.colour[2] * 255);
                }
#endif
                lights.push_back(g);
            }
        }
        OwnLights(lights);
        Lamps(lights);
    } else {
        g_own.clear();
        g_shots.clear();
        g_effects_seen.clear();
    }
    std::lock_guard lock(g_lights_mutex);
    g_game_lights.swap(lights);
}

}  // namespace lighting
