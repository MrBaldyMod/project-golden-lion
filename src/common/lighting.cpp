// Lighting (lighting.h, docs/PLAN.md M12), step 1: the groundwork.
//
// In play the world is drawn into the frame's target with depth, then the depth alone is cleared (flags 1) and the
// first-person weapon drawn, then the HUD (pretransformed, no depth test). So the world's depth is whole just before
// that clear; a frame with no weapon (cutscenes) reaches the HUD with it instead. Our passes run at whichever comes
// first.
//
// The world's vertex programs take the clip position as c0..c3 (rows: clip.x = dot(c0, position) and so on). The
// static level is drawn with no world matrix of its own, so the most common c0..c3 of a frame's world draws is its
// view x projection. Taken from the draws themselves it always belongs to the frame being drawn, which a read of the
// camera (0x2FBEA0 +0x100) from the render thread would not. Its inverse takes a pixel's clip position (x and y from
// the pixel, z from the depth buffer, stored reversed: 1 - z/w) back to the world.
#include "lighting.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>

#include "core/log.h"
#include "gpu/ext.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "widescreen.h"

namespace lighting {

int g_check_view = kOff;

namespace {

constexpr uint32_t kZAlways = 0x207;       // NV2A depth function
constexpr uint32_t kZUseW = 2;             // D3DZB_USEW
constexpr uint32_t kClearZ = 0x01, kClearTarget = 0xF0;
constexpr uint32_t kC0 = 96;               // c0 in State::vsc (hardware order, register + 96)
constexpr uint32_t kMainCamera = 0x2FBEA0;  // its view x projection at +0x100 (row vectors), for the check log
constexpr int kCandidates = 8;

// Check view. t0 the world's depth, t1 the frame as drawn so far; inv the rows of the inverse view x projection, opt
// x the view, yz the target's size in pixels.
const char* kCheckHlsl = R"(
cbuffer P : register(b1) { float4 inv[4]; float4 opt; };
Texture2D<float> depth : register(t0);
Texture2D scene : register(t1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float Depth(int2 px) { return depth.Load(int3(clamp(px, int2(0, 0), int2(opt.yz) - 1), 0)); }
// a pixel's world position; depth is stored reversed, 1 - z/w
float3 World(int2 px) {
    float2 ndc = (float2(px) + 0.5) / opt.yz * float2(2, -2) + float2(-1, 1);
    float4 c = float4(ndc, 1 - Depth(px), 1);
    float4 p = float4(dot(inv[0], c), dot(inv[1], c), dot(inv[2], c), dot(inv[3], c));
    return p.xyz / p.w;
}
// the eye: its clip position is (0, 0, z, 0)
float3 Eye() {
    float4 e = float4(inv[0].z, inv[1].z, inv[2].z, inv[3].z);
    return e.xyz / e.w;
}
// from the nearer neighbour on each axis, so an edge takes the surface the pixel is on
float3 Normal(int2 px, float3 c) {
    float3 r = World(px + int2(1, 0)) - c, l = c - World(px - int2(1, 0));
    float3 u = World(px + int2(0, 1)) - c, d = c - World(px - int2(0, 1));
    float3 dx = dot(r, r) < dot(l, l) ? r : l;
    float3 dy = dot(u, u) < dot(d, d) ? u : d;
    float3 n = cross(dx, dy);
    n = dot(n, n) > 0 ? normalize(n) : float3(0, 0, 1);
    return dot(n, Eye() - c) < 0 ? -n : n;
}
float4 check(O i) : SV_Target {
    int2 px = int2(i.p.xy);
    float3 col = scene.Load(int3(px, 0)).rgb;
    float d = Depth(px);
    float3 w = World(px);
    float3 fw = max(fwidth(w), 1e-4);
    float dist = length(w - Eye());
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

// render thread only
struct Frame {
    int view = kOff;        // g_check_view as of the frame's start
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

void Run(gpu::Context& c) {
    Frame& f = g_frame;
    f.done = true;
    const Frame::Candidate* vp = Chosen();
    if (!vp || !f.rt || !f.ds) return;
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
    float p[20] = {};
    if (!Invert(vp->m, p)) return;
    Report(*vp);
    ID3D12Resource* scene = c.Feedback(*f.rt);
    if (!scene) return;
    c.Transition(f.rt->res.Get(), f.rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.Transition(f.ds->res.Get(), f.ds->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    p[16] = float(f.view);
    p[17] = float(f.rt->w);
    p[18] = float(f.rt->h);
    ID3D12Resource* src[3] = {f.ds->res.Get(), scene, nullptr};
    DXGI_FORMAT fmt[3] = {DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS, f.rt->fmt, DXGI_FORMAT_UNKNOWN};
    c.Pass(kCheckHlsl, "check", f.rt->fmt, c.View(*f.rt), f.rt->w, f.rt->h, src, fmt, p, -1.0f, 20);
    c.Unbind();
    f.ran = true;
    g_passes++;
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

bool Bound(gpu::Context& c, const gpu::State& s, gpu::Target* rt, gpu::Target* ds, bool pretransformed) {
    Frame& f = g_frame;
    if (f.view == kOff || f.done || !f.in_play || !rt) return false;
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
    if (f.view == kOff || f.done || !f.world || !f.ds) return;
    // the depth alone, of the world's depth buffer: the first-person weapon is next
    // (a target keeps its surface's virtual address, the state the physical one)
    if ((flags & kClearZ) && !(flags & kClearTarget) && mem::VirtualFromPhysical(s.zs.data) == f.ds->data) Run(c);
}

void FrameDone() {
    Frame& f = g_frame;
    const Frame::Candidate* vp = Chosen();
    uint64_t packed = uint64_t(std::min<uint32_t>(f.world_draws, 0xFFFFFF)) |
                      uint64_t(std::min<uint32_t>(vp ? vp->n : 0, 0xFFFFFF)) << 24 | uint64_t(f.ran) << 48;
    g_stats.store(packed, std::memory_order_relaxed);
    g_stat_passes.store(g_passes, std::memory_order_relaxed);
    int view = std::atomic_ref<int>(g_check_view).load(std::memory_order_relaxed);
    f = Frame{};
    f.view = view;
    f.in_play = view != kOff && widescreen::InPlay();
}

Stats LastStats() {
    uint64_t p = g_stats.load(std::memory_order_relaxed);
    return {uint32_t(p & 0xFFFFFF), uint32_t((p >> 24) & 0xFFFFFF), g_stat_passes.load(std::memory_order_relaxed),
            ((p >> 48) & 1) != 0};
}

}  // namespace lighting
