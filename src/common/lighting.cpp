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

#include "app/app.h"
#include "core/log.h"
#include "gpu/ext.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "widescreen.h"

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

namespace lighting {

bool g_atmosphere = false;
bool g_editing = false;
int g_check_view = kOff;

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

// ---- shaders ----

// shared: t0 the world's depth, inv the inverse view x projection's rows, opt.yz the target's size in pixels
const char* kCommonHlsl = R"(
Texture2D<float> depth : register(t0);
Texture2D scene : register(t1);
SamplerState ls : register(s0);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float Depth(int2 px, float2 size) { return depth.Load(int3(clamp(px, int2(0, 0), int2(size) - 1), 0)); }
// a pixel's world position; depth is stored reversed, 1 - z/w
float3 World(float4 m[4], int2 px, float2 size) {
    float2 ndc = (float2(px) + 0.5) / size * float2(2, -2) + float2(-1, 1);
    float4 c = float4(ndc, 1 - Depth(px, size), 1);
    float4 p = float4(dot(m[0], c), dot(m[1], c), dot(m[2], c), dot(m[3], c));
    return p.xyz / p.w;
}
// the eye: its clip position is (0, 0, z, 0)
float3 Eye(float4 m[4]) {
    float4 e = float4(m[0].z, m[1].z, m[2].z, m[3].z);
    return e.xyz / e.w;
}
)";

// check view: t1 the frame so far; opt.x the view
const char* kCheckBody = R"(
cbuffer P : register(b1) { float4 inv[4]; float4 opt; };
// from the nearer neighbour on each axis, so an edge takes the surface the pixel is on
float3 Normal(int2 px, float3 c) {
    float3 r = World(inv, px + int2(1, 0), opt.yz) - c, l = c - World(inv, px - int2(1, 0), opt.yz);
    float3 u = World(inv, px + int2(0, 1), opt.yz) - c, d = c - World(inv, px - int2(0, 1), opt.yz);
    float3 dx = dot(r, r) < dot(l, l) ? r : l;
    float3 dy = dot(u, u) < dot(d, d) ? u : d;
    float3 n = cross(dx, dy);
    n = dot(n, n) > 0 ? normalize(n) : float3(0, 0, 1);
    return dot(n, Eye(inv) - c) < 0 ? -n : n;
}
float4 check(O i) : SV_Target {
    int2 px = int2(i.p.xy);
    float3 col = scene.Load(int3(px, 0)).rgb;
    float d = Depth(px, opt.yz);
    float3 w = World(inv, px, opt.yz);
    float3 fw = max(fwidth(w), 1e-4);
    float dist = length(w - Eye(inv));
    float dw = max(fwidth(dist), 1e-4);
    int view = (int)opt.x;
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
    if (view == 2) return float4(Normal(px, w) * 0.5 + 0.5, 1);  // world normal: a floor keeps its colour as you turn
    // distance from the eye: fades over about 40 units, a band every 10
    float g = exp(-dist / 40);
    float band = 1 - saturate(abs(frac(dist / 10 + 0.5) - 0.5) / (dw / 10 * 1.5));
    return float4(lerp(g.xxx, float3(1, 0.6, 0.1), band * 0.8), 1);
}
)";

// god rays, half size: sun.xy its place (0..1 of the frame), sun.z the strength faded by where it is, sun.w the
// frame's width over height; ray: length, decay, threshold, glow; size: the frame's size, the sun's radius
const char* kRaysBody = R"(
cbuffer P : register(b1) { float4 sun; float4 ray; float4 size; };
static const int kSteps = 48;
float3 Shine(float2 uv) {
    int2 px = int2(uv * size.xy);
    if (any(px < 0) || any(px >= int2(size.xy))) return 0;
    if (Depth(px, size.xy) > 0) return 0;  // something in front of the sky
    float3 c = scene.Load(int3(px, 0)).rgb;
    float l = max(c.r, max(c.g, c.b));
    float s = saturate((l - ray.z) / max(1 - ray.z, 1e-3));
    float2 dv = (uv - sun.xy) * float2(sun.w, 1);
    float g = ray.w * pow(saturate(1 - length(dv) / max(size.z, 1e-3)), 2);
    return c * s + g;
}
float4 rays(O i) : SV_Target {
    float2 step = (sun.xy - i.uv) * ray.x / kSteps;
    // each pixel starts a little along its first step (a hash of the pixel), so the steps don't show as bands
    float j = frac(52.9829189 * frac(dot(i.p.xy, float2(0.06711056, 0.00583715))));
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
    return float4(total > 0 ? acc / total * sun.z : 0, 1);
}
)";

// the frame with fog and the rays: t2 the rays (half size, filtered); sunc the rays' colour times strength; fogc the
// fog's colour and its density a unit; fogp: start, rays on; opt.yz the frame's size
const char* kCompositeBody = R"(
cbuffer P : register(b1) { float4 inv[4]; float4 opt; float4 sunc; float4 fogc; float4 fogp; };
Texture2D raytex : register(t2);
float4 composite(O i) : SV_Target {
    int2 px = int2(i.p.xy);
    float4 col = scene.Load(int3(px, 0));
    if (fogc.w > 0 && Depth(px, opt.yz) > 0) {
        float dist = length(World(inv, px, opt.yz) - Eye(inv));
        float f = 1 - exp(-max(dist - fogp.x, 0) * fogc.w);
        col.rgb = lerp(col.rgb, fogc.rgb, f);
    }
    if (fogp.y > 0) col.rgb += raytex.SampleLevel(ls, i.uv, 0).rgb * sunc.rgb;
    return col;
}
)";

const std::string kCheckHlsl = std::string(kCommonHlsl) + kCheckBody;
const std::string kRaysHlsl = std::string(kCommonHlsl) + kRaysBody;
const std::string kCompositeHlsl = std::string(kCommonHlsl) + kCompositeBody;

// inverse of a 4x4 matrix (rows), false when singular
bool Invert(const float m[16], float out[16]) {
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
#   sun_glow            a bright disc at the sun added to what shines, for skies with no sun drawn (0 none)
#   sun_size            its radius, of the screen height
#   fog                 fog density, per 100 units past fog_start (0 none)
#   fog_start           units from the eye where the fog starts
#   fog_colour          RRGGBB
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
    f("sun_glow", p.sun_glow);
    f("sun_size", p.sun_size);
    f("fog", p.fog);
    f("fog_start", p.fog_start);
    colour("fog_colour", p.fog_colour);
}

std::string WriteParams(const Params& p) {
    char b[1024];
    std::snprintf(b, sizeof(b),
                  "sun_yaw = %.1f\nsun_pitch = %.1f\nsun_colour = \"%06X\"\nrays = %.3g\nrays_length = %.3g\n"
                  "rays_decay = %.4g\nrays_threshold = %.3g\nrays_reach = %.0f\nsun_glow = %.3g\nsun_size = %.3g\nfog = %.3g\n"
                  "fog_start = %.3g\nfog_colour = \"%06X\"\n",
                  p.sun_yaw, p.sun_pitch, p.sun_colour, p.rays, p.rays_length, p.rays_decay, p.rays_threshold,
                  p.rays_reach, p.sun_glow, p.sun_size, p.fog, p.fog_start, p.fog_colour);
    return b;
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

struct Frame {
    int view = kOff;          // g_check_view as of the frame's start
    bool atmosphere = false;  // rays or fog to draw this frame
    Params params;
    bool in_play = false;   // as of the frame's start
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

// the half-size rays texture and its target view
struct RaysTexture {
    ComPtr<ID3D12Resource> res;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    ComPtr<ID3D12DescriptorHeap> heap;
    uint32_t w = 0, h = 0;
};
RaysTexture g_rays;

bool EnsureRays(gpu::Context& c, uint32_t w, uint32_t h) {
    RaysTexture& r = g_rays;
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
    td.Format = kRaysFormat;
    td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = kRaysFormat;
    r.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, r.state, &cv, IID_PPV_ARGS(&r.res)))) {
        LOGR("lighting: could not make the %ux%u rays texture", w, h);
        return false;
    }
    dev->CreateRenderTargetView(r.res.Get(), nullptr, r.heap->GetCPUDescriptorHandleForHeapStart());
    r.w = w;
    r.h = h;
    return true;
}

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

void Atmosphere(gpu::Context& c, const float vp[16], const float inv[16], ID3D12Resource* scene) {
    Frame& f = g_frame;
    const Params& p = f.params;
    gpu::Target& rt = *f.rt;
    DXGI_FORMAT dfmt = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
    float sun_uv[2] = {0.5f, 0.5f}, fade = 0;
    bool rays = p.rays > 0 && SunOnScreen(vp, p, sun_uv, fade);
    if (rays && EnsureRays(c, std::max(1u, rt.w / 2), std::max(1u, rt.h / 2))) {
        c.Transition(g_rays.res.Get(), g_rays.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        float k[12] = {sun_uv[0], sun_uv[1], fade, float(rt.w) / float(rt.h),
                       std::clamp(p.rays_length, 0.05f, 1.0f), std::clamp(p.rays_decay, 0.5f, 1.0f),
                       std::clamp(p.rays_threshold, 0.0f, 0.99f), std::max(p.sun_glow, 0.0f),
                       float(rt.w), float(rt.h), std::max(p.sun_size, 0.001f), 0};
        ID3D12Resource* src[3] = {f.ds->res.Get(), scene, nullptr};
        DXGI_FORMAT fmt[3] = {dfmt, rt.fmt, DXGI_FORMAT_UNKNOWN};
        c.Pass(kRaysHlsl.c_str(), "rays", kRaysFormat, g_rays.heap->GetCPUDescriptorHandleForHeapStart(), g_rays.w,
               g_rays.h, src, fmt, k, -1.0f, 12);
        c.Transition(g_rays.res.Get(), g_rays.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        g_passes++;
    } else {
        rays = false;
    }
    if (!rays && !(p.fog > 0)) return;
    float k[32] = {};
    std::memcpy(k, inv, 16 * sizeof(float));
    k[17] = float(rt.w);
    k[18] = float(rt.h);
    Rgb(p.sun_colour, k + 20);
    for (int i = 0; i < 3; i++) k[20 + i] *= p.rays;
    Rgb(p.fog_colour, k + 24);
    k[27] = std::max(p.fog, 0.0f) / 100.0f;
    k[28] = p.fog_start;
    k[29] = rays ? 1.0f : 0.0f;
    c.Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* src[3] = {f.ds->res.Get(), scene, rays ? g_rays.res.Get() : nullptr};
    DXGI_FORMAT fmt[3] = {dfmt, rt.fmt, kRaysFormat};
    c.Pass(kCompositeHlsl.c_str(), "composite", rt.fmt, c.View(rt), rt.w, rt.h, src, fmt, k, -1.0f, 32);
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
    float inv[16];
    if (!Invert(vp->m, inv)) return;
    if (f.view != kOff) Report(*vp);
    ID3D12Resource* scene = c.Feedback(*f.rt);
    if (!scene) return;
    c.Transition(f.ds->res.Get(), f.ds->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (f.view != kOff) {
        float p[20] = {};
        std::memcpy(p, inv, sizeof(inv));
        p[16] = float(f.view);
        p[17] = float(f.rt->w);
        p[18] = float(f.rt->h);
        c.Transition(f.rt->res.Get(), f.rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        ID3D12Resource* src[3] = {f.ds->res.Get(), scene, nullptr};
        DXGI_FORMAT fmt[3] = {DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, f.rt->fmt, DXGI_FORMAT_UNKNOWN};
        c.Pass(kCheckHlsl.c_str(), "check", f.rt->fmt, c.View(*f.rt), f.rt->w, f.rt->h, src, fmt, p, -1.0f, 20);
        f.ran = true;
        g_passes++;
    } else {
        Atmosphere(c, vp->m, inv, scene);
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
    if (f.done || !f.in_play || !rt) return false;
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
    if (pretransformed && !depth && f.world) {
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
    if (g_rays.res) c.Release(std::move(g_rays.res));
    g_rays.res.Reset();
    g_rays.w = g_rays.h = 0;
}

void FrameDone() {
    Frame& f = g_frame;
    const Frame::Candidate* vp = Chosen();
    uint64_t packed = uint64_t(std::min<uint32_t>(f.world_draws, 0xFFFFFF)) |
                      uint64_t(std::min<uint32_t>(vp ? vp->n : 0, 0xFFFFFF)) << 24 | uint64_t(f.ran) << 48;
    g_stats.store(packed, std::memory_order_relaxed);
    g_stat_passes.store(g_passes, std::memory_order_relaxed);
    int view = std::atomic_ref<int>(g_check_view).load(std::memory_order_relaxed);
    bool wanted = std::atomic_ref<bool>(g_atmosphere).load(std::memory_order_relaxed) ||
                  std::atomic_ref<bool>(g_editing).load(std::memory_order_relaxed);
    f = Frame{};
    f.view = view;
    if (wanted && view == kOff) {
        CheckFile();
        f.params = LevelParams();
        f.atmosphere = f.params.rays > 0 || f.params.fog > 0;
    }
    f.in_play = (view != kOff || f.atmosphere) && widescreen::InPlay();
}

Stats LastStats() {
    uint64_t p = g_stats.load(std::memory_order_relaxed);
    return {uint32_t(p & 0xFFFFFF), uint32_t((p >> 24) & 0xFFFFFF), g_stat_passes.load(std::memory_order_relaxed),
            ((p >> 48) & 1) != 0};
}

}  // namespace lighting
