// SMAA anti-aliasing (smaa.h, docs/antialiasing.md). Three full screen passes over the frame, the reference SMAA 1x
// (third_party/smaa, preset high, luma edges): edges into an R8G8 texture, blending weights into an R8G8B8A8 one
// (with the precomputed area and search textures), then the frame blended with its neighbours along the edges.
// They run at the frame's first 2D draw after the world in play: the first-person weapon is anti-aliased, the HUD,
// text and the pause screen drawn over the result are not.
#include "smaa.h"

#include <wrl/client.h>

#include <atomic>
#include <cstring>
#include <string>

#include "AreaTex.h"
#include "SearchTex.h"
#include "core/log.h"
#include "gpu/ext.h"
#include "smaa_hlsl.h"
#include "widescreen.h"

using Microsoft::WRL::ComPtr;

namespace smaa {

bool g_enabled = true;

namespace {

constexpr uint32_t kZAlways = 0x207;  // NV2A depth function
constexpr DXGI_FORMAT kEdgesFormat = DXGI_FORMAT_R8G8_UNORM;
constexpr DXGI_FORMAT kWeightsFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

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
    if (t.res && t.w == w && t.h == h) return true;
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

// the frame being drawn
struct Frame {
    bool active = false;  // SMAA on and the game in play, as of the frame's start
    bool world = false;   // the world (or the weapon) has been drawn into the frame
    bool done = false;    // the passes ran, or won't this frame
};
Frame g_frame;

void Run(gpu::Context& c, gpu::Target& rt) {
    uint32_t w = rt.w, h = rt.h;
    if (!EnsureLookup(c, g_area, DXGI_FORMAT_R8G8_UNORM, AREATEX_WIDTH, AREATEX_HEIGHT, AREATEX_PITCH, areaTexBytes) ||
        !EnsureLookup(c, g_search, DXGI_FORMAT_R8_UNORM, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT, SEARCHTEX_PITCH,
                      searchTexBytes) ||
        !EnsureTarget(c, g_edges, kEdgesFormat, "edges", w, h) ||
        !EnsureTarget(c, g_weights, kWeightsFormat, "weights", w, h)) {
        return;
    }
    static uint32_t told_w = 0, told_h = 0;
    if (told_w != w || told_h != h) {
        LOGR("smaa: on, %ux%u", w, h);
        told_w = w;
        told_h = h;
    }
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

    // the frame blended along the edges, into the frame itself
    c.Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    {
        ID3D12Resource* src[4] = {frame, g_weights.res.Get(), nullptr, nullptr};
        DXGI_FORMAT fmt[4] = {rt.fmt, kWeightsFormat, DXGI_FORMAT_UNKNOWN, DXGI_FORMAT_UNKNOWN};
        c.Pass(hlsl.c_str(), "blend", rt.fmt, c.View(rt), w, h, src, fmt, k, -1.0f, 4);
    }
    c.Transition(rt.res.Get(), rt.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c.Unbind();
}

}  // namespace

bool Bound(gpu::Context& c, const gpu::State& s, gpu::Target* rt, gpu::Target* ds, bool pretransformed) {
    Frame& f = g_frame;
    if (!f.active || f.done || !rt) return false;
    uint32_t gw, gh;
    c.GuestSize(gw, gh);
    if (rt->gw != gw || rt->gh != gh) return false;  // the frame itself, not a texture drawn to
    bool depth = s.rs[gpu::kRsZEnable] && s.simple[gpu::kMZFunc >> 2] != kZAlways;
    if (!pretransformed) {
        if (depth && ds) f.world = true;
        return false;
    }
    // the first 2D draw after the world and the weapon: the HUD, a cutscene's bars, the pause screen
    if (depth || !f.world) return false;
    f.done = true;
    Run(c, *rt);
    return true;
}

void Reset(gpu::Context& c) {
    Drop(c, g_edges);
    Drop(c, g_weights);
}

void FrameDone() {
    g_frame = Frame{};
    g_frame.active = std::atomic_ref<bool>(g_enabled).load(std::memory_order_relaxed) && widescreen::InPlay();
}

}  // namespace smaa
