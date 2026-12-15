// Anti-aliasing (smaa.h, docs/antialiasing.md).
// SMAA: three full screen passes over the frame, the reference SMAA 1x (third_party/smaa, preset high, luma edges):
// edges into an R8G8 texture, blending weights into an R8G8B8A8 one (with the precomputed area and search textures),
// then the frame blended with its neighbours along the edges. They run at the frame's first 2D draw after the world
// in play: the first-person weapon is anti-aliased, the HUD, text and the pause screen drawn over it are not.
// TAA (with SMAA): every 3D draw into the frame is shifted by the frame's jitter (8 sub-pixel offsets in turn). At the
// depth clear before the weapon, where the world's depth is whole, a motion pass finds where each pixel was in the
// last frame (its world point from the depth through this frame's view x projection, then the last frame's). After
// SMAA, the resolve blends the frame with the history (sampled there, Catmull-Rom) clipped to the colours around the
// pixel now, so what moved or appeared doesn't trail; the weapon's pixels (depth after the clear) are not moved. Then a
// contrast-adaptive sharpen (after AMD's CAS) into the frame. The history is the resolve's output, before sharpening.
#include "smaa.h"

#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <string>

#include "AreaTex.h"
#include "SearchTex.h"
#include "core/log.h"
#include "gpu/ext.h"
#include "kernel/memory.h"
#include "lighting.h"
#include "smaa_hlsl.h"
#include "widescreen.h"

using Microsoft::WRL::ComPtr;

namespace smaa {

bool g_enabled = false;
bool g_taa = false;
uint32_t g_sharpen = 50;

namespace {

constexpr uint32_t kZAlways = 0x207;  // NV2A depth function
constexpr uint32_t kClearZ = 0x01, kClearTarget = 0xF0;
constexpr DXGI_FORMAT kEdgesFormat = DXGI_FORMAT_R8G8_UNORM;
constexpr DXGI_FORMAT kWeightsFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr DXGI_FORMAT kMotionFormat = DXGI_FORMAT_R16G16_FLOAT;
constexpr DXGI_FORMAT kHistoryFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
constexpr DXGI_FORMAT kDepthView = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;  // the depth target's depth, as lighting reads it
constexpr int kJitters = 8;

const char* kBefore = R"(
cbuffer P : register(b1) { float4 metrics; };  // 1/width, 1/height, width, height
#define SMAA_RT_METRICS metrics
#define SMAA_PRESET_HIGH
#define SMAA_CUSTOM_SL 1
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);
#define SMAATexture2D(tex) Texture2D tex
#define SMAATexturePass2D(tex) tex
#define SMAASampleLevelZero(tex, coord) tex.SampleLevel(LinearSampler, coord, 0)
#define SMAASampleLevelZeroPoint(tex, coord) tex.SampleLevel(PointSampler, coord, 0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) tex.SampleLevel(LinearSampler, coord, 0, offset)
#define SMAASample(tex, coord) tex.Sample(LinearSampler, coord)
#define SMAASamplePoint(tex, coord) tex.Sample(PointSampler, coord)
#define SMAASampleOffset(tex, coord, offset) tex.Sample(LinearSampler, coord, offset)
#define SMAAGather(tex, coord) tex.Gather(LinearSampler, coord, 0)
#define SMAA_FLATTEN [flatten]
#define SMAA_BRANCH [branch]
)";

const char* kAfter = R"(
Texture2D tex0 : register(t0);
Texture2D tex1 : register(t1);
Texture2D tex2 : register(t2);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
// t0 the frame
float4 edges(O i) : SV_Target {
    float4 off[3];
    SMAAEdgeDetectionVS(i.uv, off);
    return float4(SMAALumaEdgeDetectionPS(i.uv, off, tex0), 0, 0);
}
// t0 the edges, t1 the area texture, t2 the search texture
float4 weights(O i) : SV_Target {
    float2 pix;
    float4 off[3];
    SMAABlendingWeightCalculationVS(i.uv, pix, off);
    return SMAABlendingWeightCalculationPS(i.uv, pix, off, tex0, tex1, tex2, float4(0, 0, 0, 0));
}
// t0 the frame, t1 the weights
float4 blend(O i) : SV_Target {
    float4 off;
    SMAANeighborhoodBlendingVS(i.uv, off);
    return SMAANeighborhoodBlendingPS(i.uv, off, tex0, tex1);
}
)";

const std::string& Hlsl() {
    static const std::string s = std::string(kBefore) + reinterpret_cast<const char*>(kSmaaHlsl) + kAfter;
    return s;
}

// a texture of ours: a target (edges, weights) or a lookup texture (area, search)
struct Texture {
    ComPtr<ID3D12Resource> res;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    ComPtr<ID3D12DescriptorHeap> heap;  // its target view
    uint32_t w = 0, h = 0;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
};
Texture g_edges, g_weights, g_area, g_search;

void Drop(gpu::Context& c, Texture& t) {
    if (t.res) c.Release(std::move(t.res));
    t.res.Reset();
    t.w = t.h = 0;
}

ComPtr<ID3D12Resource> Make(ID3D12Device* dev, DXGI_FORMAT format, uint32_t w, uint32_t h, bool target,
                            D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = format;
    td.SampleDesc.Count = 1;
    td.Flags = target ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = format;
    ComPtr<ID3D12Resource> r;
    if (FAILED(dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, state, target ? &cv : nullptr,
                                            IID_PPV_ARGS(&r)))) {
        return nullptr;
    }
    return r;
}

// a w x h target of ours, made again when the frame's size changes
bool EnsureTarget(gpu::Context& c, Texture& t, DXGI_FORMAT format, const char* name, uint32_t w, uint32_t h) {
    if (t.res && t.w == w && t.h == h && t.fmt == format) return true;
    Drop(c, t);
    ID3D12Device* dev = c.Device();
    if (!t.heap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{};
        hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        hd.NumDescriptors = 1;
        if (FAILED(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&t.heap)))) return false;
    }
    t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    t.res = Make(dev, format, w, h, true, t.state);
    if (!t.res) {
        LOGR("smaa: could not make the %ux%u %s texture", w, h, name);
        return false;
    }
    dev->CreateRenderTargetView(t.res.Get(), nullptr, t.heap->GetCPUDescriptorHandleForHeapStart());
    t.w = w;
    t.h = h;
    t.fmt = format;
    return true;
}

// a lookup texture uploaded once from its bytes (pitch bytes a row)
bool EnsureLookup(gpu::Context& c, Texture& t, DXGI_FORMAT format, uint32_t w, uint32_t h, uint32_t pitch,
                  const unsigned char* bytes) {
    if (t.res) return true;
    ID3D12Device* dev = c.Device();
    t.state = D3D12_RESOURCE_STATE_COPY_DEST;
    t.res = Make(dev, format, w, h, false, t.state);
    if (!t.res) return false;
    D3D12_RESOURCE_DESC td = t.res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
    UINT64 total = 0;
    dev->GetCopyableFootprints(&td, 0, 1, 0, &fp, nullptr, nullptr, &total);
    D3D12_HEAP_PROPERTIES up{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = total;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    ComPtr<ID3D12Resource> buf;
    void* p = nullptr;
    if (FAILED(dev->CreateCommittedResource(&up, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                            IID_PPV_ARGS(&buf))) ||
        FAILED(buf->Map(0, nullptr, &p))) {
        t.res.Reset();
        return false;
    }
    for (uint32_t y = 0; y < h; y++)
        std::memcpy(static_cast<uint8_t*>(p) + fp.Offset + size_t(y) * fp.Footprint.RowPitch, bytes + size_t(y) * pitch,
                    pitch);
    buf->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource = t.res.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource = buf.Get();
    src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    src.PlacedFootprint = fp;
    c.List()->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    c.Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    c.Release(std::move(buf));  // once the GPU has copied it
    t.w = w;
    t.h = h;
    return true;
}

// TAA's passes: motion (at the depth clear), resolve and sharpen (after SMAA)
const char* kTaaHlsl = R"(
cbuffer P : register(b1) {
    float4 size;     // width, height, 1 / width, 1 / height
    float4 opt;      // resolve: history usable, weapon depth in t3; sharpen: strength 0..1
    float4 rows[4];  // motion: this frame's ndc and stored depth to the world
    float4 prev[4];  // motion: the last frame's view x projection (rows)
};
Texture2D tex0 : register(t0);
Texture2D tex1 : register(t1);
Texture2D tex2 : register(t2);
Texture2D<float> depth3 : register(t3);
SamplerState ls : register(s0);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float4 Mul(float4 m[4], float4 v) { return float4(dot(m[0], v), dot(m[1], v), dot(m[2], v), dot(m[3], v)); }

// t3 the world's depth (stored reversed, 0 where nothing was drawn): where the pixel was in the last frame, as a uv
// offset; off the frame (4, 4) when it was behind the eye
float4 motion(O i) : SV_Target {
    int2 px = int2(i.p.xy);
    float2 uv = (float2(px) + 0.5) * size.zw;
    float2 ndc = uv * float2(2, -2) + float2(-1, 1);
    float d = depth3.Load(int3(px, 0));
    float4 q;
    if (d > 0) {
        float4 p = Mul(rows, float4(ndc, d, 1));
        q = Mul(prev, float4(p.xyz / p.w, 1));
    } else {
        // the sky: a direction from the eye, as if endlessly far
        float4 e = float4(rows[0].z, rows[1].z, rows[2].z, rows[3].z);
        float4 p = Mul(rows, float4(ndc, 0.5, 1));
        q = Mul(prev, float4(p.xyz / p.w - e.xyz / e.w, 0));
    }
    if (!(q.w > 1e-6)) return float4(4, 4, 0, 0);
    float2 puv = q.xy / q.w * float2(0.5, -0.5) + 0.5;
    return float4(puv - uv, 0, 0);
}

float3 ToYCoCg(float3 c) {
    return float3(dot(c, float3(0.25, 0.5, 0.25)), dot(c, float3(0.5, 0, -0.5)), dot(c, float3(-0.25, 0.5, -0.25)));
}
float3 FromYCoCg(float3 c) { return float3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z); }

// the history at uv, Catmull-Rom from 5 bilinear taps (keeps it from going soft frame after frame)
float3 History(float2 uv) {
    float2 pos = uv * size.xy;
    float2 c = floor(pos - 0.5) + 0.5;
    float2 f = pos - c;
    float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    float2 w3 = f * f * (-0.5 + 0.5 * f);
    float2 w12 = w1 + w2;
    float2 t0 = (c - 1) * size.zw, t3 = (c + 2) * size.zw, t12 = (c + w2 / w12) * size.zw;
    float3 r = tex1.SampleLevel(ls, float2(t12.x, t0.y), 0).rgb * (w12.x * w0.y) +
               tex1.SampleLevel(ls, float2(t0.x, t12.y), 0).rgb * (w0.x * w12.y) +
               tex1.SampleLevel(ls, t12, 0).rgb * (w12.x * w12.y) +
               tex1.SampleLevel(ls, float2(t3.x, t12.y), 0).rgb * (w3.x * w12.y) +
               tex1.SampleLevel(ls, float2(t12.x, t3.y), 0).rgb * (w12.x * w3.y);
    float sum = w12.x * w0.y + w0.x * w12.y + w12.x * w12.y + w3.x * w12.y + w12.x * w3.y;
    return max(r / sum, 0);
}

// t0 the frame after SMAA, t1 the history, t2 the motion, t3 the depth now (the weapon's, opt.y set)
float4 resolve(O i) : SV_Target {
    int2 px = int2(i.p.xy);
    int2 hi = int2(size.xy) - 1;
    float4 now = tex0.Load(int3(px, 0));
    if (opt.x == 0) return float4(now.rgb, 0);
    float3 m1 = 0, m2 = 0, lo = 1e9, up = -1e9;
    [unroll] for (int y = -1; y <= 1; y++) {
        [unroll] for (int x = -1; x <= 1; x++) {
            float3 s = ToYCoCg(tex0.Load(int3(clamp(px + int2(x, y), 0, hi), 0)).rgb);
            m1 += s;
            m2 += s * s;
            lo = min(lo, s);
            up = max(up, s);
        }
    }
    m1 /= 9;
    float3 sigma = sqrt(max(m2 / 9 - m1 * m1, 0));
    bool weapon = opt.y != 0 && depth3.Load(int3(px, 0)) > 0;
    float2 mv = weapon ? float2(0, 0) : tex2.Load(int3(px, 0)).xy;
    float2 uv = (float2(px) + 0.5) * size.zw + mv;
    if (any(uv < 0) || any(uv > 1)) return float4(now.rgb, 0);
    // the history clipped toward the middle of the colours around the pixel now (variance clipping)
    float3 h = ToYCoCg(History(uv));
    float g = weapon ? 1.0 : 1.25;
    float3 bl = max(lo, m1 - g * sigma), bh = min(up, m1 + g * sigma);
    float3 mid = 0.5 * (bh + bl), ext = 0.5 * (bh - bl) + 1e-4;
    float3 rel = abs((h - mid) / ext);
    float most = max(rel.x, max(rel.y, rel.z));
    if (most > 1) h = mid + (h - mid) / most;
    float3 hist = FromYCoCg(h);
    // more of the new frame while moving (less smear); each weighed down by its brightness (no flicker from a lone
    // bright pixel)
    float speed = length(mv * size.xy);
    float a = lerp(0.1, 0.25, saturate(speed / 16));
    float wn = a / (1 + dot(now.rgb, float3(0.299, 0.587, 0.114)));
    float wh = (1 - a) / (1 + dot(hist, float3(0.299, 0.587, 0.114)));
    return float4((now.rgb * wn + hist * wh) / (wn + wh), 0);
}

// t0 the resolved frame: sharpened by the contrast around each pixel (less where it is already strong); t1 the frame
// after SMAA, for its alpha
float4 sharpen(O i) : SV_Target {
    int2 px = int2(i.p.xy);
    int2 hi = int2(size.xy) - 1;
    float4 c = tex0.Load(int3(px, 0));
    float3 a = tex0.Load(int3(clamp(px + int2(0, -1), 0, hi), 0)).rgb;
    float3 b = tex0.Load(int3(clamp(px + int2(-1, 0), 0, hi), 0)).rgb;
    float3 d = tex0.Load(int3(clamp(px + int2(1, 0), 0, hi), 0)).rgb;
    float3 e = tex0.Load(int3(clamp(px + int2(0, 1), 0, hi), 0)).rgb;
    c.a = tex1.Load(int3(px, 0)).a;
    if (opt.x <= 0) return c;
    float3 mn = min(c.rgb, min(min(a, b), min(d, e)));
    float3 mx = max(c.rgb, max(max(a, b), max(d, e)));
    float3 amp = sqrt(saturate(min(mn, 1 - mx) / max(mx, 1e-5)));
    float3 w = amp * (-1 / lerp(8.0, 5.0, opt.x));
    return float4(saturate((c.rgb + (a + b + d + e) * w) / (1 + 4 * w)), c.a);
}
)";

// the frame being drawn
struct Frame {
    bool active = false;  // SMAA on and the game in play, as of the frame's start
    bool taa = false;     // ... and TAA
    bool world = false;   // the world (or the weapon) has been drawn into the frame
    bool done = false;    // the passes ran, or won't this frame
    bool motion = false;  // the motion pass ran (g_motion is this frame's)
    bool weapon = false;  // the depth was cleared for the weapon: what depth there is now is the weapon's
    gpu::Target* ds = nullptr;  // the world's depth target
    float m[16];          // this frame's view x projection, kept for the next frame's motion
    bool m_known = false;
    float jitter[2] = {0, 0};  // this frame's shift, in the frame's pixels
};
Frame g_frame;
uint32_t g_gw = 0, g_gh = 0;  // the title's back buffer, as of the last draw

// TAA across frames
Texture g_cur, g_motion, g_history[2];
int g_latest = 0;              // g_history[g_latest] is the last frame's result
uint64_t g_frames = 0;         // frames presented
uint64_t g_resolved = ~0ull;   // the frame whose resolve made g_history[g_latest]
float g_prev_m[16];            // that frame's view x projection
bool g_prev_known = false;

float Halton(int i, int base) {
    float f = 1, r = 0;
    for (; i > 0; i /= base) {
        f /= float(base);
        r += f * float(i % base);
    }
    return r;
}

// where each pixel was in the last frame (g_motion), from the world's depth in f.ds; false when it can't be known
bool Motion(gpu::Context& c) {
    Frame& f = g_frame;
    f.motion = false;
    float m[16], rows[16];
    if (!f.ds || !lighting::FrameView(m, rows)) return false;
    std::memcpy(f.m, m, sizeof(m));
    f.m_known = true;
    if (!g_prev_known || g_resolved + 1 != g_frames) return false;
    uint32_t w = f.ds->w, h = f.ds->h;
    if (!EnsureTarget(c, g_motion, kMotionFormat, "motion", w, h)) return false;
    float k[40] = {float(w), float(h), 1.0f / float(w), 1.0f / float(h)};
    std::memcpy(k + 8, rows, sizeof(rows));
    std::memcpy(k + 24, g_prev_m, sizeof(g_prev_m));
    c.Transition(f.ds->res.Get(), f.ds->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    c.Transition(g_motion.res.Get(), g_motion.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* src[4] = {nullptr, nullptr, nullptr, f.ds->res.Get()};
    DXGI_FORMAT fmt[4] = {DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, kDepthView};
    c.Pass(kTaaHlsl, "motion", kMotionFormat, g_motion.heap->GetCPUDescriptorHandleForHeapStart(), w, h, src, fmt, k,
           -1.0f, 40);
    c.Transition(g_motion.res.Get(), g_motion.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    f.motion = true;
    return true;
}

void Run(gpu::Context& c, gpu::Target& rt) {
    Frame& f = g_frame;
    uint32_t w = rt.w, h = rt.h;
    if (!EnsureLookup(c, g_area, DXGI_FORMAT_R8G8_UNORM, AREATEX_WIDTH, AREATEX_HEIGHT, AREATEX_PITCH, areaTexBytes) ||
        !EnsureLookup(c, g_search, DXGI_FORMAT_R8_UNORM, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, SEARCHTEX_PITCH,
                      searchTexBytes) ||
        !EnsureTarget(c, g_edges, kEdgesFormat, "edges", w, h) ||
        !EnsureTarget(c, g_weights, kWeightsFormat, "weights", w, h)) {
        return;
    }
    bool taa = f.taa && f.ds && f.ds->w == w && f.ds->h == h && EnsureTarget(c, g_cur, rt.fmt, "frame", w, h) &&
               EnsureTarget(c, g_history[0], kHistoryFormat, "history", w, h) &&
               EnsureTarget(c, g_history[1], kHistoryFormat, "history", w, h);
    static uint32_t told_w = 0, told_h = 0;
    static bool told_taa = false;
    if (told_w != w || told_h != h || told_taa != taa) {
        LOGR("smaa: on, %ux%u%s", w, h, taa ? ", taa" : "");
        told_w = w;
        told_h = h;
        told_taa = taa;
    }
    // a cutscene has no weapon clear: the world's depth is still whole here
    if (taa && !f.motion && !f.weapon) Motion(c);

    ID3D12Resource* frame = c.Feedback(rt);  // a copy of the frame to read
    if (!frame) return;
    float k[4] = {1.0f / float(w), 1.0f / float(h), float(w), float(h)};
    const std::string& hlsl = Hlsl();

    // edges: the pass writes only where it finds one
    c.Transition(g_edges.res.Get(), g_edges.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE eh = g_edges.heap->GetCPUDescriptorHandleForHeapStart();
    const float zero[4] = {0, 0, 0, 0};
    c.List()->ClearRenderTargetView(eh, zero, 0, nullptr);
    {
        ID3D12Resource* src[4] = {frame, nullptr, nullptr, nullptr};
        DXGI_FORMAT fmt[4] = {rt.fmt, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
        c.Pass(hlsl.c_str(), "edges", kEdgesFormat, eh, w, h, src, fmt, k, -1.0f, 4);
    }
    c.Transition(g_edges.res.Get(), g_edges.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    // blending weights, every pixel
    c.Transition(g_weights.res.Get(), g_weights.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    {
        ID3D12Resource* src[4] = {g_edges.res.Get(), g_area.res.Get(), g_search.res.Get(), nullptr};
        DXGI_FORMAT fmt[4] = {kEdgesFormat, DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_UNKNOWN};
        c.Pass(hlsl.c_str(), "weights", kWeightsFormat, g_weights.heap->GetCPUDescriptorHandleForHeapStart(), w, h,
               src, fmt, k, -1.0f, 4);
    }
    c.Transition(g_weights.res.Get(), g_weights.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    // the frame blended along the edges: into the frame itself, or for TAA into our copy
    D3D12_CPU_DESCRIPTOR_HANDLE out = c.View(rt);
    if (taa) {
        c.Transition(g_cur.res.Get(), g_cur.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        out = g_cur.heap->GetCPUDescriptorHandleForHeapStart();
    } else {
        c.Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    {
        ID3D12Resource* src[4] = {frame, g_weights.res.Get(), nullptr, nullptr};
        DXGI_FORMAT fmt[4] = {rt.fmt, kWeightsFormat, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
        c.Pass(hlsl.c_str(), "blend", rt.fmt, out, w, h, src, fmt, k, -1.0f, 4);
    }

    if (taa) {
        c.Transition(g_cur.res.Get(), g_cur.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Texture& last = g_history[g_latest];
        Texture& next = g_history[1 - g_latest];
        bool usable = f.motion && g_resolved + 1 == g_frames;
        float p[8] = {float(w), float(h), 1.0f / float(w), 1.0f / float(h), usable ? 1.0f : 0.0f,
                      f.weapon ? 1.0f : 0.0f, 0, 0};
        c.Transition(last.res.Get(), last.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        c.Transition(next.res.Get(), next.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        c.Transition(f.ds->res.Get(), f.ds->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        {
            ID3D12Resource* src[4] = {g_cur.res.Get(), last.res.Get(), usable ? g_motion.res.Get() : nullptr,
                                      f.ds->res.Get()};
            DXGI_FORMAT fmt[4] = {rt.fmt, kHistoryFormat, kMotionFormat, kDepthView};
            c.Pass(kTaaHlsl, "resolve", kHistoryFormat, next.heap->GetCPUDescriptorHandleForHeapStart(), w, h, src,
                   fmt, p, -1.0f, 8);
        }
        c.Transition(next.res.Get(), next.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        g_latest = 1 - g_latest;
        g_resolved = g_frames;
        g_prev_known = f.m_known;
        if (f.m_known) std::memcpy(g_prev_m, f.m, sizeof(f.m));

        // sharpened into the frame
        p[4] = float(std::min<uint32_t>(std::atomic_ref<uint32_t>(g_sharpen).load(std::memory_order_relaxed), 100)) /
               100.0f;
        p[5] = 0;
        c.Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        {
            ID3D12Resource* src[4] = {next.res.Get(), g_cur.res.Get(), nullptr, nullptr};
            DXGI_FORMAT fmt[4] = {kHistoryFormat, rt.fmt, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
            c.Pass(kTaaHlsl, "sharpen", rt.fmt, c.View(rt), w, h, src, fmt, p, -1.0f, 8);
        }
    }
    c.Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.Unbind();
}

}  // namespace

bool TracksView() {
    return std::atomic_ref<bool>(g_enabled).load(std::memory_order_relaxed) &&
           std::atomic_ref<bool>(g_taa).load(std::memory_order_relaxed);
}

bool Bound(gpu::Context& c, const gpu::State& s, gpu::Target* rt, gpu::Target* ds, bool pretransformed) {
    Frame& f = g_frame;
    c.GuestSize(g_gw, g_gh);
    if (!f.active || f.done || !rt) return false;
    if (rt->gw != g_gw || rt->gh != g_gh) return false;  // the frame itself, not a texture drawn to
    bool depth = s.rs[gpu::kRsZEnable] && s.simple[gpu::kMZFunc >> 2] != kZAlways;
    if (!pretransformed) {
        if (depth && ds) {
            f.world = true;
            if (!f.weapon) f.ds = ds;
        }
        return false;
    }
    // the first 2D draw after the world and the weapon: the HUD, a cutscene's bars, the pause screen
    if (depth || !f.world) return false;
    f.done = true;
    Run(c, *rt);
    return true;
}

void Clearing(gpu::Context& c, const gpu::State& s, uint32_t flags) {
    Frame& f = g_frame;
    if (!f.taa || f.done || f.weapon || !f.world || !f.ds) return;
    // the depth alone, of the world's depth buffer: the first-person weapon is next, the world's depth is whole
    if ((flags & kClearZ) && !(flags & kClearTarget) && mem::VirtualFromPhysical(s.zs.data) == f.ds->data) {
        Motion(c);
        f.weapon = true;
        c.Unbind();
    }
}

void Jitter(bool pretransformed, const gpu::Target* rt, float* jitter) {
    const Frame& f = g_frame;
    if (!f.taa || f.done || pretransformed || !rt || rt->gw != g_gw || rt->gh != g_gh || !rt->w || !rt->h) return;
    jitter[0] = f.jitter[0] * 2.0f / float(rt->w);
    jitter[1] = -f.jitter[1] * 2.0f / float(rt->h);
}

void Reset(gpu::Context& c) {
    for (Texture* t : {&g_edges, &g_weights, &g_cur, &g_motion, &g_history[0], &g_history[1]}) Drop(c, *t);
    g_prev_known = false;
}

void FrameDone() {
    g_frames++;
    g_frame = Frame{};
    Frame& f = g_frame;
    f.active = std::atomic_ref<bool>(g_enabled).load(std::memory_order_relaxed) && widescreen::InPlay();
    f.taa = f.active && TracksView();
    if (f.taa) {
        int n = int(g_frames % kJitters) + 1;  // Halton (2, 3), the first 8 after 0
        f.jitter[0] = Halton(n, 2) - 0.5f;
        f.jitter[1] = Halton(n, 3) - 0.5f;
    }
}

}  // namespace smaa
