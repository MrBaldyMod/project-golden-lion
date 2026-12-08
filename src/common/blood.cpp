// Blood (docs/blood.md, M11).
//
// The hit. The soldier's bullet hit handler (0x69100, virtual +0x60, thiscall on the soldier; GC
// CSoldierObject::HandleBulletCollision) takes the bullet and the collision. The collision's contact (+0x18) has the
// body's outward normal at +0, the point at +0x10 and the body part at +0x24. The handler fills a hit record of 0x18
// bytes: +0 the shooter, +4 the damage (whole, after the part's scaling), +8 the side hit, +0xC the bullet's kind,
// +0x10 the part, +0x14 a burst count; and sends it to the soldier's script as event 43 (0x2E850, the script object
// at soldier +0x2300). The bullet's virtual +0x40 writes its forward vector. World units are metres, z up.
//
// The world line test, as the player controller does it at 0x61BDF: the world node [0x2FC1A0] gives its bounding
// volume through its virtual +0x30 (argument 0). A CLine3 (start, end, end - start, length, length squared, two
// "valid" bytes at +0x38/+0x39; 0x40 bytes) is wrapped as a line volume by 0x918C0 (thiscall on 0x50 bytes, the
// line). A CCollision (0x90050 builds it: +0x18 the first contact, +0x1C the count) is filled by the volume's
// virtual +0x24 (line volume, collision, 0) while the byte at 0x143E08 is 1; it returns 1 for no hit, 3 for a hit.
// It adds no contacts and leaves the time at -1 (with the byte at 0 too), so the point is found by halving the line.
// Contacts (if any) are pooled and linked through +0x2C; 0x900F0 gives them back. A contact has the normal at +0, the point at +0x10
// and the surface triangle at +0x24, whose +0xC low 11 bits (signed) are the material; the material's decal index is
// the int16 at +2 of its 12-byte entry in [[0x2FC2EC] + 0x34] (as GetDecalIndex 0xA99D0), -1 for none.
//
// The splats are decals of our own: a bin per texture, copied from the game's last bin (vtable 0x12FF98: Link
// 0x45260 at +0xC, HasDecals 0x452F0 at +0x10; +4/+8 siblings, +0x1C count, +0x20 the first decal) with its material
// (+0x28) rebuilt by 0x4AD10 from a texture header in the game's own shape format: +0 the format (0x7D, 32-bit ARGB),
// +4/+6 width and height, +0xC flags (0x2000 swizzled, the mip count less one in bits 28-31), the pixels from +0x10.
// The bins are linked after Init as children of the manager's scene node (manager +0x24, children at +0x30), which the
// scene walk (0x71920) draws through Link.
#include "blood.h"

#define NOMINMAX
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "cpu/x86_context.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

// a line for each hit and what became of it, in the dev build only
#if MOHF_DEV
#define HIT_LOG(...) LOGR(__VA_ARGS__)
#else
#define HIT_LOG(...) ((void)0)
#endif

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

namespace blood {
namespace {

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

// the hit
constexpr uint32_t kScriptObject = 0x2300;  // soldier: its script object
constexpr uint32_t kContact = 0x18;         // collision: the contact
constexpr uint32_t kForward = 0x40;         // vtable: forward vector into a 16-byte buffer
constexpr uint32_t kEventHit = 43;

// the world line test
constexpr uint32_t kWorldNode = 0x2FC1A0;
constexpr uint32_t kLineVolume = 0x918C0;
constexpr uint32_t kCollisionInit = 0x90050, kCollisionClear = 0x900F0;
constexpr uint32_t kTestFlag = 0x143E08;
constexpr uint32_t kMaterials = 0x2FC2EC;

// the decals
constexpr uint32_t kManager = 0x19A3E8;
constexpr uint32_t kBins = 0x40, kBinBytes = 0x80, kGameBins = 13;
constexpr uint32_t kChildren = 0x30;              // manager: first bin (its scene node's first child)
constexpr uint32_t kPrev = 4, kNext = 8, kCount = 0x1C, kHead = 0x20, kMaterial = 0x28;
constexpr uint32_t kBuildMaterial = 0x4AD10;      // thiscall on the material, the texture header
constexpr uint32_t kDecal = 0x68, kDecalNext = 0x60;
constexpr uint32_t kMaxSplats = kSplatsMax;  // the ring's room; blood_splats of it are used
constexpr uint32_t kMaxTextures = 8;

// how the splats are made
constexpr float kReach = 2.0f;        // metres along the bullet's path past the body
constexpr float kConeDeg = 4.0f;      // jitter of that path
constexpr float kSize = 0.6f;         // splat width in metres, before the random scale
constexpr float kRaise = 0.01f;       // off the surface
constexpr float kGroundRadius = 0.5f;  // ground splat: a random point within this of the hit (horizontally)
constexpr float kGroundAhead = 0.3f;   // the circle's centre that far on along the bullet's path
constexpr float kGroundDrop = 3.0f;    // how far down to look for the ground
constexpr float kGroundSize = 0.7f;    // ground splat width before the random scale

enum Kind { kWall, kGround, kKinds };
const char* const kKindDir[kKinds] = {"wall", "ground"};

struct Hit {
    bool active = false;
    uint32_t soldier = 0, script = 0;
    float point[3]{}, normal[3]{}, dir[3]{};
    uint32_t part = 0;
    bool record = false;
    int32_t damage = 0;
    uint32_t side = 0, kind = 0, shooter = 0;
};
Hit g_hit;
uint32_t g_scratch = 0;  // guest memory: the forward vector, the line, the line volume, the collision

struct Splat {
    uint32_t decal = 0;  // its 0x68 bytes in guest memory
    uint32_t bin = 0;    // which of our bins
    bool used = false;
};
std::vector<uint32_t> g_textures;  // texture headers (contiguous memory)
std::vector<int> g_kinds;          // each texture's kind
std::vector<uint32_t> g_bins;      // our bins (system region), one per texture
Splat g_splats[kMaxSplats];
uint32_t g_ring = 0;     // splats kept: blood_splats, taken when the splats are first made
bool g_manager = false;  // the decal manager's Init has run
uint32_t g_next = 0;
bool g_loaded = false;
std::mt19937 g_rng{std::random_device{}()};

float F(uint32_t va) {
    float v;
    std::memcpy(&v, ::kernel::HostPtr(va), 4);
    return v;
}
void WF(uint32_t va, float v) { std::memcpy(::kernel::HostPtr(va), &v, 4); }

float Rand(float lo, float hi) { return std::uniform_real_distribution<float>(lo, hi)(g_rng); }

[[maybe_unused]] const char* PartName(uint32_t part) {
    if (part <= 1) return "head";
    if (part == 2 || (part >= 9 && part <= 12)) return "torso";
    return "limb";
}

struct V3 {
    float x = 0, y = 0, z = 0;
};
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 Norm(V3 a) {
    float l = std::sqrt(Dot(a, a));
    return l > 1e-6f ? a * (1.0f / l) : V3{};
}

// ---- textures ----

fs::path ResourceDir() {
    std::error_code ec;
    fs::path p = app::ExeDir();
    for (int i = 0; i <= 5 && !p.empty(); i++, p = p.parent_path()) {
        if (fs::is_directory(p / "resources", ec)) return p / "resources";
        if (p == p.parent_path()) break;
    }
    return {};
}

uint32_t Swizzle(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    uint32_t r = 0, bit = 1;
    for (uint32_t m = 1; m < w || m < h; m <<= 1) {
        if (m < w) {
            if (x & m) r |= bit;
            bit <<= 1;
        }
        if (m < h) {
            if (y & m) r |= bit;
            bit <<= 1;
        }
    }
    return r;
}

uint32_t Pow2Below(uint32_t v, uint32_t cap) {
    uint32_t p = 1;
    while (p * 2 <= v && p * 2 <= cap) p *= 2;
    return p;
}

// a PNG as BGRA with straight alpha, scaled to powers of two (at most 1024); empty if unreadable
std::vector<uint8_t> LoadImage(const fs::path& path, uint32_t& w, uint32_t& h) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> wic;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> conv;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (SUCCEEDED(hr))
        hr = wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                                            &decoder);
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    UINT fw = 0, fh = 0;
    if (SUCCEEDED(hr)) hr = frame->GetSize(&fw, &fh);
    if (FAILED(hr) || !fw || !fh) return {};
    w = Pow2Below(fw, 1024);
    h = Pow2Below(fh, 1024);
    ComPtr<IWICBitmapSource> src = frame;
    if (w != fw || h != fh) {
        ComPtr<IWICBitmapScaler> scaler;
        hr = wic->CreateBitmapScaler(&scaler);
        if (SUCCEEDED(hr)) hr = scaler->Initialize(frame.Get(), w, h, WICBitmapInterpolationModeFant);
        if (FAILED(hr)) return {};
        src = scaler;
    }
    hr = wic->CreateFormatConverter(&conv);
    if (SUCCEEDED(hr))
        hr = conv->Initialize(src.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                              WICBitmapPaletteTypeCustom);
    std::vector<uint8_t> px(size_t(w) * h * 4);
    if (SUCCEEDED(hr)) hr = conv->CopyPixels(nullptr, w * 4, UINT(px.size()), px.data());
    if (FAILED(hr)) return {};
    if (w != fw || h != fh) LOGR("blood: %s is %ux%u, scaled to %ux%u (powers of two)", path.filename().string().c_str(),
                                 fw, fh, w, h);
    return px;
}

// the next mip level: a 2x2 box, colour weighted by alpha so clear pixels don't darken the edges
std::vector<uint8_t> Half(const std::vector<uint8_t>& px, uint32_t w, uint32_t h, uint32_t& nw, uint32_t& nh) {
    nw = std::max(1u, w / 2);
    nh = std::max(1u, h / 2);
    std::vector<uint8_t> out(size_t(nw) * nh * 4);
    for (uint32_t y = 0; y < nh; y++)
        for (uint32_t x = 0; x < nw; x++) {
            float c[3] = {}, a = 0;
            int n = 0;
            for (uint32_t dy = 0; dy < 2; dy++)
                for (uint32_t dx = 0; dx < 2; dx++) {
                    uint32_t sx = std::min(w - 1, x * 2 + dx), sy = std::min(h - 1, y * 2 + dy);
                    const uint8_t* p = &px[(size_t(sy) * w + sx) * 4];
                    float pa = p[3] / 255.0f;
                    for (int k = 0; k < 3; k++) c[k] += p[k] * pa;
                    a += pa;
                    n++;
                }
            uint8_t* o = &out[(size_t(y) * nw + x) * 4];
            for (int k = 0; k < 3; k++) o[k] = uint8_t(a > 0 ? std::clamp(c[k] / a, 0.0f, 255.0f) : 0);
            o[3] = uint8_t(std::clamp(a / n * 255.0f + 0.5f, 0.0f, 255.0f));
        }
    return out;
}

// a texture header in the game's shape format, the swizzled mip chain after it, in contiguous memory
uint32_t MakeTexture(const fs::path& path) {
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> px = LoadImage(path, w, h);
    if (px.empty()) {
        LOGR("blood: can't read %s", path.string().c_str());
        return 0;
    }
    std::vector<std::vector<uint8_t>> levels{px};
    std::vector<std::pair<uint32_t, uint32_t>> dims{{w, h}};
    while ((dims.back().first > 1 || dims.back().second > 1) && levels.size() < 16) {
        uint32_t nw, nh;
        levels.push_back(Half(levels.back(), dims.back().first, dims.back().second, nw, nh));
        dims.push_back({nw, nh});
    }
    uint32_t bytes = 0x10;
    for (auto& l : levels) bytes += uint32_t(l.size());
    uint32_t va = mem::AllocContiguous(bytes, 0, 0xFFFFFFFF, 0x1000);
    if (!va) {
        LOGR("blood: no memory for %s (%u KB)", path.string().c_str(), bytes / 1024);
        return 0;
    }
    ::kernel::W32(va, 0x7D);
    uint16_t wh[2] = {uint16_t(w), uint16_t(h)};
    std::memcpy(::kernel::HostPtr(va + 4), wh, 4);
    ::kernel::W32(va + 8, 0);
    ::kernel::W32(va + 0xC, 0x2000u | (uint32_t(levels.size() - 1) << 28));
    uint8_t* out = static_cast<uint8_t*>(::kernel::HostPtr(va + 0x10));
    for (size_t l = 0; l < levels.size(); l++) {
        uint32_t lw = dims[l].first, lh = dims[l].second;
        for (uint32_t y = 0; y < lh; y++)
            for (uint32_t x = 0; x < lw; x++)
                std::memcpy(out + size_t(Swizzle(x, y, lw, lh)) * 4, &levels[l][(size_t(y) * lw + x) * 4], 4);
        out += levels[l].size();
    }
    LOGR("blood: %s, %ux%u, %zu levels, %u KB", path.filename().string().c_str(), w, h, levels.size(), bytes / 1024);
    return va;
}

void LoadTextures() {
    g_loaded = true;
    fs::path dir = ResourceDir();
    if (dir.empty()) {
        LOGR("blood: no resources folder beside the exe or above it; no blood splats");
        return;
    }
    for (int kind = 0; kind < kKinds; kind++) {
        fs::path sub = dir / "blood" / kKindDir[kind];
        std::vector<fs::path> files;
        std::error_code ec;
        for (auto& e : fs::directory_iterator(sub, ec)) {
            std::wstring ext = e.path().extension().wstring();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
            if (e.is_regular_file() && ext == L".png") files.push_back(e.path());
        }
        std::sort(files.begin(), files.end());
        if (files.size() > kMaxTextures) files.resize(kMaxTextures);
        size_t n = 0;
        for (auto& f : files)
            if (uint32_t t = MakeTexture(f)) {
                g_textures.push_back(t);
                g_kinds.push_back(kind);
                n++;
            }
        LOGR("blood: %zu %s textures from %s%s", n, kKindDir[kind], sub.string().c_str(),
             !n && kind == kGround ? " (ground splats use the wall textures)" : "");
    }
}

// ---- our bins ----

bool InChildren(uint32_t bin) {
    uint32_t n = 0;
    for (uint32_t b = ::kernel::R32(kManager + kChildren); b && n < 64; b = ::kernel::R32(b + kNext), n++)
        if (b == bin) return true;
    return false;
}

// joins a bin to the manager's children after the first, as Init links its own
void Link(uint32_t bin) {
    uint32_t head = ::kernel::R32(kManager + kChildren);
    if (!head) {
        ::kernel::W32(kManager + kChildren, bin);
        ::kernel::W32(bin + kPrev, 0);
        ::kernel::W32(bin + kNext, 0);
        return;
    }
    uint32_t next = ::kernel::R32(head + kNext);
    ::kernel::W32(bin + kNext, next);
    if (next) ::kernel::W32(next + kPrev, bin);
    ::kernel::W32(bin + kPrev, head);
    ::kernel::W32(head + kNext, bin);
}

// each bin's list from the splats in use, newest first
void Relink() {
    for (uint32_t b : g_bins) {
        ::kernel::W32(b + kHead, 0);
        ::kernel::W32(b + kCount, 0);
    }
    for (uint32_t k = 0; k < g_ring; k++) {
        const Splat& s = g_splats[(g_next + g_ring - 1 - k) % g_ring];
        if (!s.used || s.bin >= g_bins.size()) continue;
        uint32_t b = g_bins[s.bin];
        ::kernel::W32(s.decal + kDecalNext, ::kernel::R32(b + kHead));
        ::kernel::W32(b + kHead, s.decal);
        ::kernel::W32(b + kCount, ::kernel::R32(b + kCount) + 1);
    }
}

// ---- the world line test ----

struct Contact {
    V3 point, normal;
    int decal = -1;
};

// one world test of the line a-b with the byte at 0x143E08 set to flag: 0 nothing, 1 a hit without contacts (the
// yes/no test), 2 a hit with its nearest contact in out
int Test(X86Context& ctx, V3 a, V3 b, uint8_t flag, Contact* out) {
    uint32_t world = ::kernel::R32(kWorldNode);
    if (!world || !g_scratch) return 0;
    uint32_t line = g_scratch + 0x10, vol = g_scratch + 0x60, col = g_scratch + 0xC0;
    std::memset(::kernel::HostPtr(line), 0, 0x40);
    V3 d = b - a;
    const float v[3][3] = {{a.x, a.y, a.z}, {b.x, b.y, b.z}, {d.x, d.y, d.z}};
    for (int r = 0; r < 3; r++)
        for (int k = 0; k < 3; k++) WF(line + r * 0x10 + k * 4, v[r][k]);
    uint32_t ecx = ctx.ecx;
    ctx.ecx = vol;
    ::kernel::CallGuest(ctx, kLineVolume, {line});
    ctx.ecx = col;
    ::kernel::CallGuest(ctx, kCollisionInit, {});
    ctx.ecx = world;
    uint32_t volume = ::kernel::CallGuest(ctx, ::kernel::R32(::kernel::R32(world) + 0x30), {0});
    int got = 0;
    if (volume) {
        uint8_t saved = *static_cast<uint8_t*>(::kernel::HostPtr(kTestFlag));
        *static_cast<uint8_t*>(::kernel::HostPtr(kTestFlag)) = flag;
        ctx.ecx = volume;
        uint32_t r = ::kernel::CallGuest(ctx, ::kernel::R32(::kernel::R32(volume) + 0x24), {vol, col, 0});
        *static_cast<uint8_t*>(::kernel::HostPtr(kTestFlag)) = saved;
        if (r != 1) got = 1;
        float best = 1e30f;
        uint32_t n = 0;
        for (uint32_t c = ::kernel::R32(col + 0x18); out && c && n < 64; c = ::kernel::R32(c + 0x2C), n++) {
            V3 p{F(c + 0x10), F(c + 0x14), F(c + 0x18)};
            float dist = Dot(p - a, p - a);
            if (dist >= best) continue;
            best = dist;
            out->point = p;
            out->normal = Norm(V3{F(c), F(c + 4), F(c + 8)});
            out->decal = -1;
            uint32_t tri = ::kernel::R32(c + 0x24), table = ::kernel::R32(kMaterials);
            if (tri && table && ::kernel::R32(table + 0x34)) {
                int32_t mat = int32_t(::kernel::R32(tri + 0xC) << 21) >> 21;
                if (mat >= 0) {
                    int16_t idx;
                    std::memcpy(&idx, ::kernel::HostPtr(::kernel::R32(table + 0x34) + uint32_t(mat) * 12 + 2), 2);
                    out->decal = idx;
                }
            }
            got = 2;
        }
        ctx.ecx = col;
        ::kernel::CallGuest(ctx, kCollisionClear, {});
    }
    ctx.ecx = ecx;
    return got;
}

// the first point where a-b meets the world, from yes/no tests: halving the part known to hit
bool Bisect(X86Context& ctx, V3 a, V3 b, V3& point, int steps = 12) {
    if (!Test(ctx, a, b, 1, nullptr)) return false;
    float lo = 0.0f, hi = 1.0f;
    for (int i = 0; i < steps; i++) {
        float mid = 0.5f * (lo + hi);
        if (Test(ctx, a, a + (b - a) * mid, 1, nullptr)) hi = mid;
        else lo = mid;
    }
    point = a + (b - a) * hi;
    return true;
}

constexpr int kDecalUnknown = -2;  // found by yes/no tests: no surface, so no material

// where a-b first meets the world. The test gives no contacts (with the byte at 0x143E08 at 0 or 1 alike), so the
// point comes from halving the line and the facing from two lines 5 cm beside it
bool LineTest(X86Context& ctx, V3 a, V3 b, Contact& out) {
    if (!Bisect(ctx, a, b, out.point)) return false;
    V3 d = Norm(b - a);
    V3 t = Norm(Cross(std::fabs(d.z) < 0.9f ? V3{0, 0, 1} : V3{1, 0, 0}, d)), u = Cross(d, t);
    constexpr float kSide = 0.05f;
    V3 p1, p2;
    out.normal = d * -1.0f;
    if (Bisect(ctx, a + t * kSide, b + t * kSide, p1) && Bisect(ctx, a + u * kSide, b + u * kSide, p2)) {
        V3 n = Norm(Cross(p1 - out.point, p2 - out.point));
        if (Dot(n, n) > 0.5f) out.normal = Dot(n, d) > 0 ? n * -1.0f : n;
    }
    out.decal = kDecalUnknown;
    return true;
}

// ---- placing ----

bool Enabled() { return std::atomic_ref<bool>(g_enabled).load(std::memory_order_relaxed); }

// the splats' vertex colour: white dimmed by blood_brightness
uint32_t Colour() {
    uint32_t pct = std::clamp(g_brightness, kBrightnessMin, 100u);
    uint32_t g = (255 * pct + 50) / 100;
    return 0xFF000000u | g << 16 | g << 8 | g;
}

// a bin of that kind at random, or of any kind if there is none of it
int PickBin(int kind) {
    std::vector<uint32_t> of;
    for (uint32_t i = 0; i < g_bins.size(); i++)
        if (g_kinds[i] == kind) of.push_back(i);
    if (of.empty())
        for (uint32_t i = 0; i < g_bins.size(); i++) of.push_back(i);
    if (of.empty()) return -1;
    return int(of[std::uniform_int_distribution<size_t>(0, of.size() - 1)(g_rng)]);
}

// the overhang check: the quad's corners and edge middles (offsets tt, uu from p) must each meet the surface within
// kFitDepth of the quad's plane, by a short line through it; else the quad hangs past an edge, around a corner or
// over a step
constexpr float kFitReach = 0.1f;   // each line starts this far in front of the plane and ends as far behind it
constexpr float kFitDepth = 0.03f;  // how far off the plane a point may meet the surface
constexpr float kFitShrink = 0.7f;  // each failed try shrinks the quad so much
constexpr int kFitTries = 3;

bool Fits(X86Context& ctx, V3 p, V3 n, V3 tt, V3 uu) {
    const float at[8][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}, {0, -1}, {1, 0}, {0, 1}, {-1, 0}};
    for (auto& o : at) {
        V3 q = p + tt * o[0] + uu * o[1], hit;
        if (!Bisect(ctx, q + n * kFitReach, q - n * kFitReach, hit, 8)) return false;
        if (std::fabs(Dot(hit - p, n)) > kFitDepth) return false;
    }
    return true;
}

// a splat of that kind at p on the surface facing n, at most size wide, randomly turned; shrunk to fit the surface
// or skipped. Gives the width placed, 0 for none.
float Place(X86Context& ctx, V3 p, V3 n, float size, int kind) {
    int bin = PickBin(kind);
    if (bin < 0) return 0;
    V3 t = Norm(Cross(std::fabs(n.z) < 0.9f ? V3{0, 0, 1} : V3{1, 0, 0}, n));
    V3 u = Cross(n, t);
    float a = Rand(0.0f, 6.2831853f), c = std::cos(a), sn = std::sin(a);
    V3 tt, uu;
    bool fits = false;
    for (int i = 0; i < kFitTries && !fits; i++, size *= kFitShrink) {
        tt = (t * c + u * sn) * (size * 0.5f);
        uu = (u * c - t * sn) * (size * 0.5f);
        fits = Fits(ctx, p, n, tt, uu);
    }
    if (!fits) return 0;
    size /= kFitShrink;
    Splat& s = g_splats[g_next];
    g_next = (g_next + 1) % g_ring;
    s.used = true;
    s.bin = uint32_t(bin);
    V3 centre = p + n * kRaise;
    const V3 corner[4] = {centre - tt - uu, centre + tt - uu, centre + tt + uu, centre - tt + uu};
    static const bool flip = [] {
        const char* v = std::getenv("MOHF_BLOOD_FLIP");
        return v && *v && *v != '0';
    }();
    const float uv[4][2] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
    for (int i = 0; i < 4; i++) {
        uint32_t v = s.decal + i * 24;
        int k = flip ? (4 - i) % 4 : i;  // the other winding, should the draw cull ours
        WF(v, corner[k].x);
        WF(v + 4, corner[k].y);
        WF(v + 8, corner[k].z);
        ::kernel::W32(v + 0xC, Colour());
        WF(v + 0x10, uv[k][0]);
        WF(v + 0x14, uv[k][1]);
    }
    Relink();
    return size;
}

void WallSplat(X86Context& ctx, const Hit& h) {
    V3 dir = Norm(V3{h.dir[0], h.dir[1], h.dir[2]});
    if (Dot(dir, dir) < 0.5f) return;
    // jitter within a cone
    V3 t = Norm(Cross(std::fabs(dir.z) < 0.9f ? V3{0, 0, 1} : V3{1, 0, 0}, dir)), u = Cross(dir, t);
    float r = std::tan(kConeDeg * 3.14159265f / 180.0f) * std::sqrt(Rand(0, 1)), a = Rand(0.0f, 6.2831853f);
    dir = Norm(dir + t * (r * std::cos(a)) + u * (r * std::sin(a)));
    V3 start{h.point[0], h.point[1], h.point[2]};
    Contact c;
    if (!LineTest(ctx, start, start + dir * kReach, c)) {
        HIT_LOG("blood:   no wall within %.1f m", kReach);
        return;
    }
    float dist = std::sqrt(Dot(c.point - start, c.point - start));
    if (std::fabs(c.normal.z) > 0.7f || Dot(c.normal, dir) > -0.2f || c.decal == -1) {
        HIT_LOG("blood:   surface %.2f m away skipped: normal %.2f %.2f %.2f, decal type %d", dist, c.normal.x,
             c.normal.y, c.normal.z, c.decal);
        return;
    }
    float want = kSize * Rand(0.8f, 1.25f);
    [[maybe_unused]] float size = Place(ctx, c.point, c.normal, want, kWall);
    HIT_LOG("blood:   wall splat %.2f m behind at %.2f %.2f %.2f, normal %.2f %.2f %.2f: %s %.2f m (of %.2f)", dist,
            c.point.x, c.point.y, c.point.z, c.normal.x, c.normal.y, c.normal.z,
            size <= 0 ? "doesn't fit," : size < want ? "shrunk to" : "placed,", size, want);
}

// a splat on the ground near the hit: a random point within kGroundRadius of a centre a little on along the bullet's
// path, at the hit's height, then down to the ground
void GroundSplat(X86Context& ctx, const Hit& h) {
    V3 hit{h.point[0], h.point[1], h.point[2]};
    V3 flat = Norm(V3{h.dir[0], h.dir[1], 0});
    float a = Rand(0.0f, 6.2831853f), r = kGroundRadius * std::sqrt(Rand(0, 1));
    V3 from = hit + flat * kGroundAhead + V3{std::cos(a) * r, std::sin(a) * r, 0};
    // not through a wall: stop short of one between the hit and that point
    V3 wall;
    if (Bisect(ctx, hit, from, wall)) {
        V3 back = Norm(hit - from);
        from = wall + back * 0.05f;
    }
    Contact c;
    if (!LineTest(ctx, from, from + V3{0, 0, -kGroundDrop}, c)) {
        HIT_LOG("blood:   no ground within %.1f m", kGroundDrop);
        return;
    }
    if (c.normal.z < 0.7f) {
        HIT_LOG("blood:   ground %.2f m down skipped: normal %.2f %.2f %.2f", from.z - c.point.z, c.normal.x,
                c.normal.y, c.normal.z);
        return;
    }
    float want = kGroundSize * Rand(0.8f, 1.3f);
    [[maybe_unused]] float size = Place(ctx, c.point, c.normal, want, kGround);
    HIT_LOG("blood:   ground splat %.2f m down at %.2f %.2f %.2f, normal %.2f %.2f %.2f: %s %.2f m (of %.2f)",
            from.z - c.point.z, c.point.x, c.point.y, c.point.z, c.normal.x, c.normal.y, c.normal.z,
            size <= 0 ? "doesn't fit," : size < want ? "shrunk to" : "placed,", size, want);
}

// the textures, our bins and their splats, made the first time blood is on after the decal manager's Init; our bins
// joined to its children. False while there is nothing to place splats with.
bool Ready(X86Context& ctx) {
    if (!g_manager) return false;
    if (!g_loaded) LoadTextures();
    if (!g_scratch) g_scratch = mem::AllocSystem(0x100, 16);
    if (g_textures.empty() || !g_scratch) return false;
    uint32_t model = kManager + kBins + (kGameBins - 1) * kBinBytes;
    if (g_bins.empty()) {
        g_ring = std::clamp(g_splats_kept, kSplatsMin, kSplatsMax);
        uint32_t decals = mem::AllocSystem(g_ring * kDecal, 16);
        if (!decals) return false;
        for (uint32_t i = 0; i < g_ring; i++) g_splats[i].decal = decals + i * kDecal;
        for (uint32_t tex : g_textures) {
            uint32_t bin = mem::AllocSystem(kBinBytes, 16);
            if (!bin) break;
            std::memcpy(::kernel::HostPtr(bin), ::kernel::HostPtr(model), kBinBytes);
            // the copy's material doesn't own the model's texture: building ours must not free it
            ::kernel::W32(bin + kMaterial + 0x28, ::kernel::R32(bin + kMaterial + 0x28) & ~1u);
            uint32_t ecx = ctx.ecx;
            ctx.ecx = bin + kMaterial;
            ::kernel::CallGuest(ctx, kBuildMaterial, {tex});
            ctx.ecx = ecx;
            g_bins.push_back(bin);
        }
        LOGR("blood: %zu splat bins made from bin %u, %u splats kept", g_bins.size(), kGameBins - 1, g_ring);
        // the scene node part of the model (vtable, its data before the material)
        for (uint32_t bin : g_bins) {
            std::memcpy(::kernel::HostPtr(bin), ::kernel::HostPtr(model), kMaterial);
            if (!InChildren(bin)) Link(bin);
        }
        Relink();
    }
    return !g_bins.empty();
}

}  // namespace

bool g_enabled = true;
uint32_t g_splats_kept = kSplatsDefault;
uint32_t g_brightness = 100;

void DecalsInit(X86Context& ctx) {
    g_manager = true;
    if (Enabled()) Ready(ctx);
}

bool Hidden(uint32_t bin) {
    if (Enabled() || std::find(g_bins.begin(), g_bins.end(), bin) == g_bins.end()) return false;
    if (::kernel::R32(bin + kHead)) DecalsReset();  // off: the splats go, as at a level's start
    return true;
}

void DecalsReset() {
    for (Splat& s : g_splats) s.used = false;
    g_next = 0;
    Relink();
}

void HitBegin(X86Context& ctx, uint32_t soldier, uint32_t bullet, uint32_t collision) {
    g_hit = {};
    if (!Enabled()) return;  // blood off: nothing of this runs
    uint32_t contact = collision ? ::kernel::R32(collision + kContact) : 0;
    if (!contact || !bullet) return;
    g_hit.active = true;
    g_hit.soldier = soldier;
    g_hit.script = ::kernel::R32(soldier + kScriptObject);
    for (int i = 0; i < 3; i++) {
        g_hit.normal[i] = F(contact + 4 * i);
        g_hit.point[i] = F(contact + 0x10 + 4 * i);
    }
    g_hit.part = ::kernel::R32(contact + 0x24);
    if (!g_scratch) g_scratch = mem::AllocSystem(0x100, 16);
    uint32_t fn = ::kernel::R32(::kernel::R32(bullet) + kForward);
    if (g_scratch && fn) {
        uint32_t ecx = ctx.ecx;
        ctx.ecx = bullet;
        ::kernel::CallGuest(ctx, fn, {g_scratch});
        ctx.ecx = ecx;
        for (int i = 0; i < 3; i++) g_hit.dir[i] = F(g_scratch + 4 * i);
    }
}

void ScriptEvent(uint32_t object, uint32_t event, uint32_t record) {
    if (!g_hit.active || event != kEventHit || object != g_hit.script || !record) return;
    g_hit.record = true;
    g_hit.shooter = ::kernel::R32(record);
    g_hit.damage = int32_t(::kernel::R32(record + 4));
    g_hit.side = ::kernel::R32(record + 8);
    g_hit.kind = ::kernel::R32(record + 0xC);
}

void HitEnd(X86Context& ctx) {
    if (!g_hit.active) return;
    [[maybe_unused]] const Hit h = g_hit;
    g_hit.active = false;
    HIT_LOG("blood: hit soldier %08X part %u (%s) at %.2f %.2f %.2f, bullet %.2f %.2f %.2f; damage %d", h.soldier, h.part,
         PartName(h.part), h.point[0], h.point[1], h.point[2], h.dir[0], h.dir[1], h.dir[2], h.damage);
    if (!Ready(ctx)) return;
    [[maybe_unused]] auto t0 = std::chrono::steady_clock::now();
    WallSplat(ctx, h);
    GroundSplat(ctx, h);
    HIT_LOG("blood:   %.2f ms", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}

}  // namespace blood
