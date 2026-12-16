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
// virtual +0x24 (TestCollision(CVolFiber), with the line volume, the collision and "asked"). Not asked, it returns
// 1 for no hit and 3 for a line past a surface, with no contacts. Asked, with the collision's line bit (+0x10 bit 0)
// set, a hit is 2 with the nearest triangle as the contact. Contacts are pooled and linked through +0x2C; 0x900F0
// gives them back. A contact has the normal at +0, the point at +0x10 and the surface triangle at +0x24, whose +0xC
// low 11 bits (signed) are the material. The material's 12-byte entry in [[0x2FC2EC] + 0x34]: bit 0 of +0 shoot-through
// (IsShootThru 0xA9A30: bullets pass, as through invisible walls), the decal index the int16 at +2 (GetDecalIndex
// 0xA99D0), -1 for none.
//
// The splats are decals of our own: a bin per texture, copied from the game's last bin (vtable 0x12FF98: Link
// 0x45260 at +0xC, HasDecals 0x452F0 at +0x10; +4/+8 siblings, +0x1C count, +0x20 the first decal) with its material
// (+0x28) rebuilt by 0x4AD10 from a texture header in the game's own shape format: +0 the format (0x62 DXT5; 0x7D is
// 32-bit ARGB), +4/+6 width and height, +0xC flags (0x2000 native layout, the mip count less one in bits 28-31), the
// pixels from +0x10.
// The bins are linked after Init as children of the manager's scene node (manager +0x24, children at +0x30), which the
// scene walk (0x71920) draws through Link.
#include "blood.h"

#define NOMINMAX
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <random>
#include <string>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "core/snapshot.h"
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
// the kill: the enemies killed statistic (0x79870, thiscall on the shell; the count) is added to only by the script
// built-in UpdatePlayerStats (stat 3, at 0x24F69), with the current script object at [0x17CEE0]. Health alone is not
// enough: a soldier's script can leave it at 0 and keep going (seen on the U-boat).
constexpr uint32_t kCurrentScript = 0x17CEE0;
// the script object's +0xC is its game object (BSGO_Soldier, vtable 0x12E864), whose script data starts with
// the health at +0x10 (GetScriptData, 0x91A20); the script takes event 43's damage off it when its thread next runs,
// and the game reads 0 or less as dead. The script object's +0x10 is its unique id, -1 once destroyed.
constexpr uint32_t kGameObject = 0xC, kUniqueId = 0x10, kHealth = 0x10;
constexpr uint32_t kSoldierObjectVtable = 0x12E864;
constexpr int kKillFrames = 120;  // gameplay frames to wait for the kill to be counted (it is by the next frame)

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
constexpr uint32_t kPiecesPer = 32;  // the most pieces a splat cut to the surface takes: the ring has room for
                                     // blood_splats splats that large, so exactly blood_splats are kept
constexpr uint32_t kMaxPieces = kSplatsMax * kPiecesPer;
constexpr uint32_t kMaxTextures = 8;

// how the splats are made
constexpr float kReach = 4.0f;        // metres along the bullet's path past the body
constexpr float kConeDeg = 4.0f;      // jitter of that path
constexpr float kSize = 0.6f;         // wall splat width in metres, before the random scale (SplatSize)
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

// each soldier's last hit, until its script has taken it: dead then, the cloud if it was to the head
struct LastHit {
    uint32_t script = 0, object = 0, id = 0;
    int32_t health = 0;  // before the hit
    bool head = false;
    float point[3]{}, normal[3]{}, dir[3]{};
    int frames = 0;
    bool killed = false;  // its script counted the kill
};
std::vector<LastHit> g_last;
uint32_t g_unmatched = 0;  // kills counted this frame by a script that is none of those
uint32_t g_scratch = 0;  // guest memory: the forward vector, the line, the line volume, the collision

// a piece of a splat: one decal (a quad; a triangle repeats its last corner)
struct Piece {
    uint32_t decal = 0;  // its 0x68 bytes in guest memory
    uint32_t bin = 0;    // which of our bins
    uint32_t splat = 0;  // which splat it is part of
    bool used = false;
};
std::vector<uint32_t> g_textures;  // texture headers (contiguous memory)
std::vector<int> g_kinds;          // each texture's kind
std::vector<uint32_t> g_bins;      // our bins (system region), one per texture
Piece g_splats[kMaxPieces];
uint32_t g_ring = 0;     // the ring's pieces: g_kept * kPiecesPer
uint32_t g_kept = 0;     // splats kept: blood_splats, taken when blood is first on and at each level start
uint32_t g_pool = 0;     // the ring's decals in guest memory
uint32_t g_splat_id = 0;
// the splats placed, oldest first: each a run of pieces in the ring
struct Live {
    uint32_t id, start, count;
};
std::deque<Live> g_live;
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

// ---- DXT5 ----
// The splat textures are DXT5 (a quarter of 32-bit ARGB's memory): 16 bytes a 4x4 block, alpha first (two 8-bit
// ends, 3-bit indices), then colour (two RGB565 ends, 2-bit indices), blocks in rows, not swizzled.

uint16_t To565(const float c[3]) {  // c: R G B, 0..255
    auto q = [](float v, int bits) {
        int m = (1 << bits) - 1;
        return uint16_t(std::clamp(int(v / 255.0f * m + 0.5f), 0, m));
    };
    return uint16_t(q(c[0], 5) << 11 | q(c[1], 6) << 5 | q(c[2], 5));
}
void From565(uint16_t v, float c[3]) {
    int r = v >> 11, g = (v >> 5) & 63, b = v & 31;
    c[0] = float((r << 3) | (r >> 2));
    c[1] = float((g << 2) | (g >> 4));
    c[2] = float((b << 3) | (b >> 2));
}

// one block from 16 BGRA texels (row major)
void EncodeBlock(const uint8_t (*t)[4], uint8_t* out) {
    // alpha: ends the block's min and max, eight steps between
    uint8_t amin = 255, amax = 0;
    for (int i = 0; i < 16; i++) amin = std::min(amin, t[i][3]), amax = std::max(amax, t[i][3]);
    out[0] = amax;
    out[1] = amin;
    float apal[8];
    apal[0] = amax;
    apal[1] = amin;
    for (int i = 1; i < 7; i++) apal[i + 1] = ((7 - i) * float(amax) + i * float(amin)) / 7.0f;
    uint64_t abits = 0;
    for (int i = 0; i < 16; i++) {
        int best = 0;
        float bd = 1e9f;
        for (int k = 0; k < 8; k++) {
            float d = std::fabs(apal[k] - t[i][3]);
            if (d < bd) bd = d, best = k;
        }
        abits |= uint64_t(best) << (3 * i);
    }
    for (int i = 0; i < 6; i++) out[2 + i] = uint8_t(abits >> (8 * i));

    // colour: the texels that show (else all), their main axis, the ends their extremes along it
    float px[16][3];
    bool use[16];
    int n = 0;
    for (int i = 0; i < 16; i++) {
        px[i][0] = t[i][2], px[i][1] = t[i][1], px[i][2] = t[i][0];
        use[i] = t[i][3] >= 8;
        n += use[i];
    }
    if (!n) std::fill(use, use + 16, true), n = 16;
    float mean[3] = {};
    for (int i = 0; i < 16; i++)
        if (use[i])
            for (int k = 0; k < 3; k++) mean[k] += px[i][k] / n;
    float cov[6] = {};  // rr rg rb gg gb bb
    for (int i = 0; i < 16; i++) {
        if (!use[i]) continue;
        float d[3] = {px[i][0] - mean[0], px[i][1] - mean[1], px[i][2] - mean[2]};
        cov[0] += d[0] * d[0], cov[1] += d[0] * d[1], cov[2] += d[0] * d[2];
        cov[3] += d[1] * d[1], cov[4] += d[1] * d[2], cov[5] += d[2] * d[2];
    }
    float axis[3] = {1, 1, 1};
    for (int it = 0; it < 8; it++) {
        float v[3] = {cov[0] * axis[0] + cov[1] * axis[1] + cov[2] * axis[2],
                      cov[1] * axis[0] + cov[3] * axis[1] + cov[4] * axis[2],
                      cov[2] * axis[0] + cov[4] * axis[1] + cov[5] * axis[2]};
        float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        if (l < 1e-6f) break;
        for (int k = 0; k < 3; k++) axis[k] = v[k] / l;
    }
    float lo = 1e9f, hi = -1e9f;
    for (int i = 0; i < 16; i++) {
        if (!use[i]) continue;
        float p = (px[i][0] - mean[0]) * axis[0] + (px[i][1] - mean[1]) * axis[1] + (px[i][2] - mean[2]) * axis[2];
        lo = std::min(lo, p), hi = std::max(hi, p);
    }
    float e0[3], e1[3];
    for (int k = 0; k < 3; k++) e0[k] = mean[k] + axis[k] * hi, e1[k] = mean[k] + axis[k] * lo;
    uint16_t c0 = To565(e0), c1 = To565(e1);
    std::memcpy(out + 8, &c0, 2);
    std::memcpy(out + 10, &c1, 2);
    float pal[4][3];
    From565(c0, pal[0]);
    From565(c1, pal[1]);
    for (int k = 0; k < 3; k++) {
        pal[2][k] = (2 * pal[0][k] + pal[1][k]) / 3.0f;
        pal[3][k] = (pal[0][k] + 2 * pal[1][k]) / 3.0f;
    }
    uint32_t cbits = 0;
    for (int i = 0; i < 16; i++) {
        int best = 0;
        float bd = 1e30f;
        for (int k = 0; k < 4; k++) {
            float d = 0;
            for (int j = 0; j < 3; j++) d += (pal[k][j] - px[i][j]) * (pal[k][j] - px[i][j]);
            if (d < bd) bd = d, best = k;
        }
        cbits |= uint32_t(best) << (2 * i);
    }
    std::memcpy(out + 12, &cbits, 4);
}

// a level (BGRA, w x h) as DXT5 blocks; edge blocks of a level under 4 texels repeat its last row and column
std::vector<uint8_t> EncodeLevel(const std::vector<uint8_t>& px, uint32_t w, uint32_t h) {
    uint32_t bw = std::max(1u, (w + 3) / 4), bh = std::max(1u, (h + 3) / 4);
    std::vector<uint8_t> out(size_t(bw) * bh * 16);
    uint8_t t[16][4];
    for (uint32_t by = 0; by < bh; by++)
        for (uint32_t bx = 0; bx < bw; bx++) {
            for (uint32_t y = 0; y < 4; y++)
                for (uint32_t x = 0; x < 4; x++) {
                    uint32_t sx = std::min(w - 1, bx * 4 + x), sy = std::min(h - 1, by * 4 + y);
                    std::memcpy(t[y * 4 + x], &px[(size_t(sy) * w + sx) * 4], 4);
                }
            EncodeBlock(t, &out[(size_t(by) * bw + bx) * 16]);
        }
    return out;
}

uint32_t Pow2Below(uint32_t v, uint32_t cap) {
    uint32_t p = 1;
    while (p * 2 <= v && p * 2 <= cap) p *= 2;
    return p;
}

constexpr uint32_t kMaxSide = 512;  // larger PNGs are scaled down: 341 KB a texture at 512x512 with its mips

// a PNG as BGRA with straight alpha, scaled to powers of two (at most kMaxSide); empty if unreadable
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
    w = Pow2Below(fw, kMaxSide);
    h = Pow2Below(fh, kMaxSide);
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

// a texture header in the game's shape format, the DXT5 mip chain after it, in contiguous memory. Format 0x62 is
// DXT5 (0x4A8E0 gives D3D format 0x0F for it; 0x60 DXT1, 0x61 DXT3), 0x2000 set as 0x4AD10 sets it for these.
uint32_t MakeTexture(const fs::path& path) {
    uint32_t w = 0, h = 0;
    std::vector<uint8_t> px = LoadImage(path, w, h);
    if (px.empty()) {
        LOGR("blood: can't read %s", path.string().c_str());
        return 0;
    }
    std::vector<std::vector<uint8_t>> blocks;
    uint32_t lw = w, lh = h;
    for (;;) {
        blocks.push_back(EncodeLevel(px, lw, lh));
        if ((lw == 1 && lh == 1) || blocks.size() >= 16) break;
        uint32_t nw, nh;
        px = Half(px, lw, lh, nw, nh);
        lw = nw, lh = nh;
    }
    uint32_t bytes = 0x10;
    for (auto& l : blocks) bytes += uint32_t(l.size());
    uint32_t va = mem::AllocContiguous(bytes, 0, 0xFFFFFFFF, 0x1000);
    if (!va) {
        LOGR("blood: no memory for %s (%u KB)", path.string().c_str(), bytes / 1024);
        return 0;
    }
    ::kernel::W32(va, 0x62);
    uint16_t wh[2] = {uint16_t(w), uint16_t(h)};
    std::memcpy(::kernel::HostPtr(va + 4), wh, 4);
    ::kernel::W32(va + 8, 0);
    ::kernel::W32(va + 0xC, 0x2000u | (uint32_t(blocks.size() - 1) << 28));
    uint8_t* out = static_cast<uint8_t*>(::kernel::HostPtr(va + 0x10));
    for (auto& l : blocks) {
        std::memcpy(out, l.data(), l.size());
        out += l.size();
    }
    LOGR("blood: %s, %ux%u DXT5, %zu levels, %u KB", path.filename().string().c_str(), w, h, blocks.size(),
         bytes / 1024);
    return va;
}

// up to kMaxTextures of each kind, a wall and a ground one in turn, so that short memory leaves both kinds some
void LoadTextures() {
    g_loaded = true;
    fs::path dir = ResourceDir();
    if (dir.empty()) {
        LOGR("blood: no resources folder beside the exe or above it; no blood splats");
        return;
    }
    std::vector<fs::path> files[kKinds];
    for (int kind = 0; kind < kKinds; kind++) {
        std::error_code ec;
        for (auto& e : fs::directory_iterator(dir / "blood" / kKindDir[kind], ec)) {
            std::wstring ext = e.path().extension().wstring();
            std::transform(ext.begin(), ext.end(), ext.begin(), ::towlower);
            if (e.is_regular_file() && ext == L".png") files[kind].push_back(e.path());
        }
        std::sort(files[kind].begin(), files[kind].end());
        if (files[kind].size() > kMaxTextures) {
            LOGR("blood: %zu %s textures, only the first %u are used", files[kind].size(), kKindDir[kind],
                 kMaxTextures);
            files[kind].resize(kMaxTextures);
        }
    }
    size_t n[kKinds] = {};
    for (size_t i = 0; i < kMaxTextures; i++)
        for (int kind = 0; kind < kKinds; kind++)
            if (i < files[kind].size())
                if (uint32_t t = MakeTexture(files[kind][i])) {
                    g_textures.push_back(t);
                    g_kinds.push_back(kind);
                    n[kind]++;
                }
    for (int kind = 0; kind < kKinds; kind++)
        LOGR("blood: %zu %s textures from %s%s", n[kind], kKindDir[kind], (dir / "blood" / kKindDir[kind]).string().c_str(),
             !n[kind] ? kind == kGround ? " (ground splats use the wall textures)" : " (wall splats use the ground textures)"
                      : "");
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

// each bin's list from the splats kept
void Relink() {
    for (uint32_t b : g_bins) {
        ::kernel::W32(b + kHead, 0);
        ::kernel::W32(b + kCount, 0);
    }
    if (!g_ring) return;
    for (const Live& l : g_live)
        for (uint32_t k = 0; k < l.count; k++) {
            const Piece& s = g_splats[(l.start + k) % g_ring];
            if (!s.used || s.splat != l.id || s.bin >= g_bins.size()) continue;
            uint32_t b = g_bins[s.bin];
            ::kernel::W32(s.decal + kDecalNext, ::kernel::R32(b + kHead));
            ::kernel::W32(b + kHead, s.decal);
            ::kernel::W32(b + kCount, ::kernel::R32(b + kCount) + 1);
        }
}

void Drop(const Live& l) {
    for (uint32_t k = 0; k < l.count; k++) {
        Piece& s = g_splats[(l.start + k) % g_ring];
        if (s.splat == l.id) s.used = false;
    }
}

// a splat placed as count pieces from ring slot start: kept, and the oldest go past blood_splats
void Commit(uint32_t id, uint32_t start, int count) {
    if (count > 0) g_live.push_back({id, start, uint32_t(count)});
    while (g_live.size() > g_kept) {
        Drop(g_live.front());
        g_live.pop_front();
    }
    Relink();
}

// the ring sized for blood_splats (when blood is first on, and at a level start after it changes); empty after
bool Room() {
    uint32_t want = std::clamp(g_splats_kept, kSplatsMin, kSplatsMax);
    for (Piece& p : g_splats) p.used = false;
    g_live.clear();
    g_next = 0;
    if (want == g_kept && g_pool) return true;
    uint32_t pool = mem::AllocSystem(want * kPiecesPer * kDecal, 16);
    if (!pool) {
        LOGR("blood: no memory for %u splats; keeping %u", want, g_kept);
        return g_pool != 0;
    }
    if (g_pool) mem::FreeSystem(g_pool);
    g_pool = pool;
    g_kept = want;
    g_ring = want * kPiecesPer;
    for (uint32_t i = 0; i < g_ring; i++) g_splats[i].decal = pool + i * kDecal;
    LOGR("blood: %u splats kept (room for %u pieces, %u KB)", g_kept, g_ring, g_ring * kDecal / 1024);
    return true;
}

// ---- the world line test ----

struct Contact {
    V3 point, normal;
    int decal = -1;
    bool shoot_thru = false;  // a surface bullets pass through (invisible walls, fences): no splat on it
    int material = -1;        // the surface's material (per level); -1 none or unknown
    int sound = 0;            // its impact sound and particle effect id (the same ids in every level)
    uint32_t effect = 0;
    uint32_t tri = 0, object = 0;  // the collision triangle (CDBTri) and the volume hit (a CCDBObject for the level)
};

// Water: there is no flag for it, so it is known by its impact effect (material entry +8; the ids are the same in every
// level). 22DE33EE is the splash (Eye of the Storm, dev log 2026-12-08). Water is shoot-through too, but a line stops
// at it: no splat on it or on the bottom under it.
constexpr uint32_t kWaterEffects[] = {0x22DE33EE};

bool Water(const Contact& c) {
    for (uint32_t e : kWaterEffects)
        if (e && c.effect == e) return true;
    return false;
}

// one world test of the line a-b with the byte at 0x143E08 set to flag: 0 nothing, 1 a hit without contacts (the
// yes/no test), 2 a hit with its nearest contact in out. Contacts come only when the test is asked for them (its
// third argument; the triangle line test 0x3AEE0 adds none otherwise); the collision's line bit (+0x10 bit 0) makes
// the world volume keep the nearest compartment's contact (0x932B0) and the triangle test give each hit as a
// contact (result 2) with the triangle.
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
        if (out) *static_cast<uint8_t*>(::kernel::HostPtr(col + 0x10)) |= 1;
        ctx.ecx = volume;
        uint32_t r = ::kernel::CallGuest(ctx, ::kernel::R32(::kernel::R32(volume) + 0x24), {vol, col, out ? 1u : 0u});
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
            out->shoot_thru = false;
            out->material = -1;
            out->sound = 0;
            out->effect = 0;
            uint32_t tri = ::kernel::R32(c + 0x24), table = ::kernel::R32(kMaterials);
            out->tri = tri;
            out->object = ::kernel::R32(c + 0x28);
            if (tri && table && ::kernel::R32(table + 0x34)) {
                int32_t mat = int32_t(::kernel::R32(tri + 0xC) << 21) >> 21;
                if (mat >= 0) {
                    uint32_t entry = ::kernel::R32(table + 0x34) + uint32_t(mat) * 12;
                    int16_t idx;
                    std::memcpy(&idx, ::kernel::HostPtr(entry + 2), 2);
                    out->decal = idx;
                    // IsShootThru 0xA9A30: bit 0 of the entry's first byte
                    out->shoot_thru = (*static_cast<uint8_t*>(::kernel::HostPtr(entry)) & 1) != 0;
                    int16_t snd;
                    std::memcpy(&snd, ::kernel::HostPtr(entry + 4), 2);
                    out->material = mat;
                    out->sound = snd;
                    out->effect = ::kernel::R32(entry + 8);  // GetParticleCRC 0xA99F0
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
constexpr int kThruMax = 8;         // shoot-through surfaces passed on one line at most
constexpr float kThruStep = 0.02f;  // how far past one the line goes on

// where a-b first meets a surface a bullet would stop at: the nearest contact, its normal facing a. A shoot-through
// surface (an invisible wall, a fence) is passed as the bullet passes it (CWorldObject::HandleBulletCollision); passed
// counts them. Should the test give no contact, the point comes from halving the line and the facing from two lines
// 5 cm beside it (no surface then).
bool LineTest(X86Context& ctx, V3 a, V3 b, Contact& out, int* passed = nullptr) {
    V3 d = Norm(b - a);
    for (int i = 0;; i++) {
        Contact c;
        int got = Test(ctx, a, b, 0, &c);
        if (got == 0) return false;
        if (got == 1) {  // a hit without a contact
            static bool told = false;
            if (!told) LOGR("blood: a line test hit without a contact; halving the line instead");
            told = true;
            break;
        }
        if (c.shoot_thru && !Water(c)) {
            if (passed) ++*passed;
            a = c.point + d * kThruStep;
            if (i + 1 >= kThruMax || Dot(b - a, d) <= 0) return false;
            continue;
        }
        out = c;
        if (Dot(out.normal, d) > 0) out.normal = out.normal * -1.0f;
        return true;
    }
    if (!Bisect(ctx, a, b, out.point)) return false;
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

constexpr uint32_t kWhite = 0xFFFFFFFF;  // the splats' vertex colour: the texture as it is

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
        V3 q = p + tt * o[0] + uu * o[1];
        Contact c;  // shoot-through surfaces passed (an invisible wall just in front of the wall), water a miss
        if (!LineTest(ctx, q + n * kFitReach, q - n * kFitReach, c) || Water(c)) return false;
        if (std::fabs(Dot(c.point - p, n)) > kFitDepth) return false;
    }
    return true;
}

// ---- cutting a splat to the surface ----
//
// The contact's +0x28 is the volume hit: a compartment's CCDBObject, +0x30 its collision database (CDB; Xbox
// CCDBObject::Init 0x3EC70 reads it there, GC has it at +4). The database (world space): +0x30 the root branch. A branch: +0 type (1 a branch, else a leaf), +4 front, +8 back, +0xC plane
// (normal, d). A leaf: +0x40 group count, +0x44 group pointers. A group: the triangles of one plane: +0 normal, +0xC d,
// +0x10 count (negated while a test has it marked), +0x14 triangle pointers. A triangle (CDBTri): three vertex
// pointers, +0xC the info word (material in its low 11 bits). GC CCDBObject::GetIntersectingTris walks it the same way.

constexpr uint32_t kCdbOfObject = 0x30;  // CCDBObject: its database
constexpr float kPlaneDot = 0.985f;     // a group's normal within ~10 degrees of the hit triangle's
constexpr float kPlaneDist = 0.03f;     // and its plane within this of the hit point
constexpr int kMaxSplatPieces = int(kPiecesPer);  // quads a splat may take
constexpr float kFullArea = 3.98f;      // of 4: the square is covered, drawn as one quad

// guest reads checked against the memory's committed regions (the walk follows the level's pointers)
struct Region {
    uint32_t lo = 0, hi = 0;
};
Region g_regions[8];
uint32_t g_region_next = 0;

bool Readable(uint32_t va, uint32_t size) {
    if (!va || (va & 3)) return false;
    for (const Region& r : g_regions)
        if (va >= r.lo && va + size <= r.hi && va + size > va) return true;
    MEMORY_BASIC_INFORMATION mi;
    if (VirtualQuery(::kernel::g_base + va, &mi, sizeof(mi)) != sizeof(mi) || mi.State != MEM_COMMIT ||
        (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    uint64_t lo = uint64_t(static_cast<uint8_t*>(mi.BaseAddress) - ::kernel::g_base);
    uint64_t hi = lo + mi.RegionSize;
    if (hi > 0xFFFFFFFFull) hi = 0xFFFFFFFFull;
    g_regions[g_region_next++ % 8] = {uint32_t(lo), uint32_t(hi)};
    return va + size <= hi;
}

V3 RV(uint32_t va) { return V3{F(va), F(va + 4), F(va + 8)}; }

struct Plane {
    V3 n;
    float d;
};

// every triangle of the database within radius r of p lying in the plane (point p, normal n): the groups on that plane
// facing the way the hit triangle's group faces (either way while it isn't found). False if the walk can't be trusted.
bool PlaneTris(uint32_t db, uint32_t hit_tri, V3 p, V3 n, float r, std::vector<uint32_t>& tris,
               std::vector<Plane>& planes) {
    if (!Readable(db, 0x38)) return false;
    uint32_t root = ::kernel::R32(db + 0x30);
    struct Group {
        uint32_t va;
        Plane plane;
        bool same;  // faces as n does
    };
    std::vector<Group> groups;
    int facing = 0;  // the hit triangle's group: 1 as n, -1 against it
    uint32_t stack[64];
    int top = 0, nodes = 0;
    if (Readable(root, 0x1C)) stack[top++] = root;
    while (top > 0) {
        uint32_t node = stack[--top];
        if (++nodes > 4096) return false;
        V3 pn = RV(node + 0xC);
        float side = Dot(pn, p) - F(node + 0x18);
        float dist = side > r ? side - r : side < -r ? side + r : 0.0f;
        for (int k = 0; k < 2; k++) {
            uint32_t child = ::kernel::R32(node + 4 + 4 * k);
            if (!child || (k == 0 ? dist < 0 : dist > 0)) continue;
            if (!Readable(child, 4)) return false;
            if (::kernel::R32(child) == 1) {
                if (!Readable(child, 0x1C) || top >= 64) return false;
                stack[top++] = child;
                continue;
            }
            if (!Readable(child, 0x44)) return false;
            uint32_t count = ::kernel::R32(child + 0x40);
            if (count > 4096 || !Readable(child + 0x44, 4 * std::max(count, 1u))) return false;
            for (uint32_t g = 0; g < count; g++) {
                uint32_t gva = ::kernel::R32(child + 0x44 + 4 * g);
                if (!Readable(gva, 0x14)) return false;
                V3 gn = RV(gva);
                float gd = F(gva + 0xC), dot = Dot(gn, n);
                if (std::fabs(dot) < kPlaneDot || std::fabs(Dot(gn, p) - gd) > kPlaneDist) continue;
                if (std::any_of(groups.begin(), groups.end(), [&](const Group& x) { return x.va == gva; })) continue;
                groups.push_back({gva, {gn, gd}, dot > 0});
            }
        }
    }
    for (const Group& g : groups) {
        int32_t count = int32_t(::kernel::R32(g.va + 0x10));
        uint32_t n_tris = uint32_t(count < 0 ? -count : count);
        if (n_tris > 4096 || !Readable(g.va + 0x14, 4 * std::max(n_tris, 1u))) return false;
        for (uint32_t t = 0; t < n_tris; t++)
            if (::kernel::R32(g.va + 0x14 + 4 * t) == hit_tri) facing = g.same ? 1 : -1;
    }
    if (!facing) return false;  // the hit triangle wasn't found: not this database, or not where it was thought
    for (const Group& g : groups) {
        if ((g.same ? 1 : -1) != facing) continue;
        int32_t count = int32_t(::kernel::R32(g.va + 0x10));
        uint32_t n_tris = uint32_t(count < 0 ? -count : count);
        for (uint32_t t = 0; t < n_tris; t++) {
            uint32_t tri = ::kernel::R32(g.va + 0x14 + 4 * t);
            if (!Readable(tri, 0x10) || std::find(tris.begin(), tris.end(), tri) != tris.end()) continue;
            tris.push_back(tri);
            planes.push_back(g.plane);
        }
    }
    return true;
}

// a triangle's material says bullets pass it (an invisible wall's face): no blood on it
bool ShootThru(uint32_t tri) {
    uint32_t table = ::kernel::R32(kMaterials);
    if (!table || !::kernel::R32(table + 0x34)) return false;
    int32_t mat = int32_t(::kernel::R32(tri + 0xC) << 21) >> 21;
    if (mat < 0) return false;
    uint32_t entry = ::kernel::R32(table + 0x34) + uint32_t(mat) * 12;
    return (*static_cast<uint8_t*>(::kernel::HostPtr(entry)) & 1) != 0;
}

// a polygon in the splat's square (s, t in -1..1) cut by s or t against a limit (Sutherland-Hodgman)
using Poly = std::vector<std::array<float, 2>>;
Poly ClipEdge(const Poly& in, int axis, float sign) {
    Poly out;
    for (size_t i = 0; i < in.size(); i++) {
        const auto& a = in[i];
        const auto& b = in[(i + 1) % in.size()];
        float da = 1.0f - sign * a[axis], db = 1.0f - sign * b[axis];  // >= 0 inside
        if (da >= 0) out.push_back(a);
        if ((da >= 0) != (db >= 0)) {
            float f = da / (da - db);
            out.push_back({a[0] + (b[0] - a[0]) * f, a[1] + (b[1] - a[1]) * f});
        }
    }
    return out;
}

float Area(const Poly& p) {
    float a = 0;
    for (size_t i = 0; i < p.size(); i++) {
        const auto& u = p[i];
        const auto& v = p[(i + 1) % p.size()];
        a += u[0] * v[1] - v[0] * u[1];
    }
    return a * 0.5f;
}

// the next ring slot for a piece of splat id; a splat whose piece it held goes whole
Piece& TakePiece(uint32_t id) {
    Piece& s = g_splats[g_next];
    if (s.used && s.splat != id) {  // only if the ring is short (it has room for blood_splats of the largest)
        auto it = std::find_if(g_live.begin(), g_live.end(), [&](const Live& l) { return l.id == s.splat; });
        if (it != g_live.end()) {
            Drop(*it);
            g_live.erase(it);
        }
    }
    g_next = (g_next + 1) % g_ring;
    return s;
}

// writes one piece: four corners on their planes, raised off the surface, with the square's UVs
void WritePiece(uint32_t id, int bin, V3 centre, V3 n, V3 ta, V3 ua, float half, const std::array<float, 2>* st,
                const Plane* pl) {
    Piece& s = TakePiece(id);
    s.used = true;
    s.bin = uint32_t(bin);
    s.splat = id;
    static const bool flip = [] {
        const char* v = std::getenv("MOHF_BLOOD_FLIP");
        return v && *v && *v != '0';
    }();
    for (int i = 0; i < 4; i++) {
        int k = flip ? (4 - i) % 4 : i;  // the other winding, should the draw cull ours
        V3 q = centre + ta * (st[k][0] * half) + ua * (st[k][1] * half);
        if (pl) {  // onto the triangle's own plane, along the splat's normal
            float dn = Dot(pl->n, n);
            if (std::fabs(dn) > 0.1f) q = q + n * ((pl->d - Dot(pl->n, q)) / dn);
        }
        q = q + n * kRaise;
        uint32_t v = s.decal + i * 24;
        WF(v, q.x);
        WF(v + 4, q.y);
        WF(v + 8, q.z);
        ::kernel::W32(v + 0xC, kWhite);
        WF(v + 0x10, (st[k][0] + 1.0f) * 0.5f);
        WF(v + 0x14, (1.0f - st[k][1]) * 0.5f);
    }
}

// the square cut to the surface's triangles. Gives the share of the square covered (0..1), -1 when the surface's
// triangles can't be had (no contact triangle, not a level database).
float PlaceCut(V3 p, V3 n, V3 ta, V3 ua, float half, int bin, const Contact& c, int& pieces) {
    pieces = 0;
    if (!c.tri || !c.object || !Readable(c.object, kCdbOfObject + 4)) return -1;
    std::vector<uint32_t> tris;
    std::vector<Plane> planes;
    if (!PlaneTris(::kernel::R32(c.object + kCdbOfObject), c.tri, p, n, half * 1.415f + 0.01f, tris, planes)) return -1;
    struct Cut {
        Poly poly;
        size_t plane;
    };
    std::vector<Cut> cuts;
    float area = 0;
    for (size_t i = 0; i < tris.size(); i++) {
        uint32_t tri = tris[i];
        if (ShootThru(tri)) continue;
        Poly poly;
        bool ok = true;
        for (int k = 0; k < 3; k++) {
            uint32_t vp = ::kernel::R32(tri + 4 * k);
            if (!Readable(vp, 12)) {
                ok = false;
                break;
            }
            V3 d = RV(vp) - p;
            poly.push_back({Dot(d, ta) / half, Dot(d, ua) / half});
        }
        if (!ok) continue;
        for (int axis = 0; axis < 2 && poly.size() >= 3; axis++)
            for (float sign : {1.0f, -1.0f})
                if (poly.size() >= 3) poly = ClipEdge(poly, axis, sign);
        if (poly.size() < 3) continue;
        float a = Area(poly);
        if (std::fabs(a) < 1e-4f) continue;
        if (a < 0) std::reverse(poly.begin(), poly.end());
        area += std::fabs(a);
        cuts.push_back({std::move(poly), i});
    }
    if (cuts.empty()) return 0;
    uint32_t id = ++g_splat_id, start = g_next;
    if (area >= kFullArea) {  // the surface covers the square: one quad, on the hit's plane
        static const std::array<float, 2> sq[4] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        WritePiece(id, bin, p, n, ta, ua, half, sq, nullptr);
        pieces = 1;
        Commit(id, start, pieces);
        return 1.0f;
    }
    for (const Cut& cut : cuts) {
        const Poly& poly = cut.poly;
        // a fan of quads: (0, i, i+1, i+2); a last triangle repeats its last corner
        for (size_t i = 1; i + 1 < poly.size() && pieces < kMaxSplatPieces; i += 2) {
            std::array<float, 2> q[4] = {poly[0], poly[i], poly[i + 1], poly[std::min(i + 2, poly.size() - 1)]};
            WritePiece(id, bin, p, n, ta, ua, half, q, &planes[cut.plane]);
            pieces++;
        }
    }
    Commit(id, start, pieces);
    return std::min(area / 4.0f, 1.0f);
}

// a splat of that kind at the contact, size wide, randomly turned, cut to the surface's triangles where it would hang
// past an edge. Without the surface's triangles (no contact triangle), the old check: shrunk to fit or skipped. Gives
// the share of the square placed (1 whole, 0 none) and the width placed.
float Place(X86Context& ctx, const Contact& c, float& size, int kind, int& pieces) {
    pieces = 0;
    int bin = PickBin(kind);
    if (bin < 0) return 0;
    V3 p = c.point, n = c.normal;
    V3 t = Norm(Cross(std::fabs(n.z) < 0.9f ? V3{0, 0, 1} : V3{1, 0, 0}, n));
    V3 u = Cross(n, t);
    float a = Rand(0.0f, 6.2831853f), co = std::cos(a), sn = std::sin(a);
    V3 ta = t * co + u * sn, ua = u * co - t * sn;  // the square's axes
    float cut = PlaceCut(p, n, ta, ua, size * 0.5f, bin, c, pieces);
    if (cut >= 0) return cut;
    static bool told = false;
    if (!told) HIT_LOG("blood:   (no collision triangles for a splat: the shrink-to-fit check instead)");
    told = true;
    V3 tt, uu;
    bool fits = false;
    for (int i = 0; i < kFitTries && !fits; i++, size *= kFitShrink) {
        tt = ta * (size * 0.5f);
        uu = ua * (size * 0.5f);
        fits = Fits(ctx, p, n, tt, uu);
    }
    if (!fits) return 0;
    size /= kFitShrink;
    static const std::array<float, 2> sq[4] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
    uint32_t id = ++g_splat_id, start = g_next;
    WritePiece(id, bin, p, n, ta, ua, size * 0.5f, sq, nullptr);
    pieces = 1;
    Commit(id, start, pieces);
    return 1.0f;
}

// a splat's width: the base times blood_size_min..blood_size_max percent, evenly
float SplatSize(float base) {
    uint32_t lo = std::clamp(g_size_min, kSizeLowest, kSizeHighest), hi = std::clamp(g_size_max, kSizeLowest, kSizeHighest);
    if (lo > hi) std::swap(lo, hi);
    return base * Rand(lo / 100.0f, hi / 100.0f);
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
    int passed = 0;
    if (!LineTest(ctx, start, start + dir * kReach, c, &passed)) {
        HIT_LOG("blood:   no wall within %.1f m (%d shoot-through passed)", kReach, passed);
        return;
    }
    float dist = std::sqrt(Dot(c.point - start, c.point - start));
    if (std::fabs(c.normal.z) > 0.7f || Dot(c.normal, dir) > -0.2f || Water(c)) {
        HIT_LOG("blood:   surface %.2f m away skipped: normal %.2f %.2f %.2f, %s", dist, c.normal.x, c.normal.y,
                c.normal.z, Water(c) ? "water" : "not a wall facing the shot");
        return;
    }
    float want = SplatSize(kSize), size = want;
    int pieces = 0;
    [[maybe_unused]] float placed = Place(ctx, c, size, kWall, pieces);
    HIT_LOG("blood:   wall splat %.2f m behind at %.2f %.2f %.2f, normal %.2f %.2f %.2f, material %d (decal type %d, "
            "sound %d, effect %08X), %d shoot-through passed: %s %.2f m (of %.2f), %.0f%% on the surface, %d pieces",
            dist, c.point.x, c.point.y, c.point.z, c.normal.x, c.normal.y, c.normal.z, c.material, c.decal, c.sound,
            c.effect, passed,
            placed <= 0 ? "none," : size < want * 0.99f ? "shrunk to" : "placed,", size, want, placed * 100.0f, pieces);
}

// a splat on the ground near the hit: a random point within kGroundRadius of a centre a little on along the bullet's
// path, at the hit's height, then down to the ground
void GroundSplat(X86Context& ctx, const Hit& h) {
    V3 hit{h.point[0], h.point[1], h.point[2]};
    V3 flat = Norm(V3{h.dir[0], h.dir[1], 0});
    float a = Rand(0.0f, 6.2831853f), r = kGroundRadius * std::sqrt(Rand(0, 1));
    V3 from = hit + flat * kGroundAhead + V3{std::cos(a) * r, std::sin(a) * r, 0};
    // not through a wall: stop short of one between the hit and that point
    Contact wall;
    if (LineTest(ctx, hit, from, wall)) {
        V3 back = Norm(hit - from);
        from = wall.point + back * 0.05f;
    }
    Contact c;
    int passed = 0;
    if (!LineTest(ctx, from, from + V3{0, 0, -kGroundDrop}, c, &passed)) {
        HIT_LOG("blood:   no ground within %.1f m (%d shoot-through passed)", kGroundDrop, passed);
        return;
    }
    if (c.normal.z < 0.7f || Water(c)) {
        HIT_LOG("blood:   ground %.2f m down skipped: normal %.2f %.2f %.2f, %s", from.z - c.point.z, c.normal.x,
                c.normal.y, c.normal.z, Water(c) ? "water" : "not flat");
        return;
    }
    float want = SplatSize(kGroundSize), size = want;
    int pieces = 0;
    [[maybe_unused]] float placed = Place(ctx, c, size, kGround, pieces);
    HIT_LOG("blood:   ground splat %.2f m down at %.2f %.2f %.2f, normal %.2f %.2f %.2f, material %d (decal type %d, "
            "sound %d, effect %08X), %d shoot-through passed: %s %.2f m (of %.2f), %.0f%% on the surface, %d pieces",
            from.z - c.point.z, c.point.x, c.point.y, c.point.z, c.normal.x, c.normal.y, c.normal.z, c.material, c.decal,
            c.sound, c.effect, passed,
            placed <= 0 ? "none," : size < want * 0.99f ? "shrunk to" : "placed,", size, want, placed * 100.0f, pieces);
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
        if (!Room()) return false;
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
        LOGR("blood: %zu splat bins made from bin %u", g_bins.size(), kGameBins - 1);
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

bool g_enabled = false;
uint32_t g_splats_kept = kSplatsDefault;
uint32_t g_size_min = kSizeMinDefault, g_size_max = kSizeMaxDefault;

void DecalsInit(X86Context& ctx) {
    g_manager = true;
    CloudFile();  // blood_cloud.toml written now if missing, so it can be edited before the first head shot
    if (Enabled()) Ready(ctx);
}

bool Ours(uint32_t bin) { return std::find(g_bins.begin(), g_bins.end(), bin) != g_bins.end(); }

bool Hidden(uint32_t bin) {
    if (Enabled() || std::find(g_bins.begin(), g_bins.end(), bin) == g_bins.end()) return false;
    if (::kernel::R32(bin + kHead)) DecalsReset();  // off: the splats go, as at a level's start
    return true;
}

void DecalsReset() {
    g_last.clear();
    g_unmatched = 0;
    if (g_pool) Room();  // also a changed blood_splats (PC Options) from this level on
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

namespace {

// the soldier's game object while it is a living soldier, else 0
uint32_t SoldierObject(uint32_t script) {
    if (!script || int32_t(::kernel::R32(script + kUniqueId)) == -1) return 0;
    uint32_t object = ::kernel::R32(script + kGameObject);
    if (!object || ::kernel::R32(object) != kSoldierObjectVtable) return 0;
    return object;
}

void Remember(const Hit& h) {
    auto it = std::find_if(g_last.begin(), g_last.end(), [&](const LastHit& l) { return l.script == h.script; });
    uint32_t object = SoldierObject(h.script);
    int32_t health = object ? int32_t(::kernel::R32(object + kHealth)) : 0;
    if (!object) {  // not a soldier any more
        if (it != g_last.end()) g_last.erase(it);
        return;
    }
    // at 0 health too: a body never has its kill counted, but a script can leave a living soldier at 0
    LastHit l;
    l.script = h.script;
    l.object = object;
    l.id = ::kernel::R32(h.script + kUniqueId);
    l.health = health;
    l.head = h.part <= 1;  // parts 0 and 1 are the head
    std::memcpy(l.point, h.point, sizeof l.point);
    std::memcpy(l.normal, h.normal, sizeof l.normal);
    std::memcpy(l.dir, h.dir, sizeof l.dir);
    if (it != g_last.end())
        *it = l;  // a later hit decides
    else
        g_last.push_back(l);
}

}  // namespace

void Killed() {
    uint32_t script = ::kernel::R32(kCurrentScript);
    for (LastHit& l : g_last)
        if (l.script == script) {
            l.killed = true;
            return;
        }
    g_unmatched++;
    HIT_LOG("blood: a kill counted by script %08X, not a soldier hit since", script);
}

void Frame(X86Context& ctx) {
    // kills counted by some other script go to soldiers whose health has just reached 0
    for (LastHit& l : g_last) {
        if (!g_unmatched) break;
        if (l.killed || SoldierObject(l.script) != l.object) continue;
        if (int32_t(::kernel::R32(l.object + kHealth)) <= 0 && l.health > 0) {
            l.killed = true;
            g_unmatched--;
        }
    }
    g_unmatched = 0;
    for (size_t i = 0; i < g_last.size();) {
        LastHit& l = g_last[i];
        bool gone = SoldierObject(l.script) != l.object || ::kernel::R32(l.script + kUniqueId) != l.id;
        int32_t health = gone ? 0 : int32_t(::kernel::R32(l.object + kHealth));
        if (l.killed) {
            HIT_LOG("blood: soldier's script %08X killed by its %s hit (health %d -> %d, %d frames on)", l.script,
                    l.head ? "head" : "body", l.health, health, l.frames);
            if (l.head && Enabled()) Cloud(ctx, l.point, l.normal, l.dir);
        } else if (!gone && health > 0 && health != l.health) {
            HIT_LOG("blood: soldier's script %08X lives (health %d -> %d, %d frames on)", l.script, l.health, health,
                    l.frames);
        } else if (!gone && ++l.frames < kKillFrames) {
            i++;
            continue;  // the hit not taken yet, or health 0 and no kill counted yet
        } else {
            HIT_LOG("blood: soldier's script %08X: no kill counted (health %d -> %d, %d frames on)", l.script, l.health,
                    health, l.frames);
        }
        g_last[i] = g_last.back();
        g_last.pop_back();
    }
}

void HitEnd(X86Context& ctx) {
    if (!g_hit.active) return;
    [[maybe_unused]] const Hit h = g_hit;
    g_hit.active = false;
    HIT_LOG("blood: hit soldier %08X part %u (%s) at %.2f %.2f %.2f, bullet %.2f %.2f %.2f; damage %d", h.soldier, h.part,
         PartName(h.part), h.point[0], h.point[1], h.point[2], h.dir[0], h.dir[1], h.dir[2], h.damage);
    if (CloudAllHits())
        Cloud(ctx, h.point, h.normal, h.dir);
    else
        Remember(h);
    if (!Ready(ctx)) return;
    [[maybe_unused]] auto t0 = std::chrono::steady_clock::now();
    WallSplat(ctx, h);
    GroundSplat(ctx, h);
    HIT_LOG("blood:   %.2f ms", std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}

void SaveState(snapshot::Writer& w) {
    w.Pod(g_hit);
    w.Vec(g_last);
    w.Pod(g_unmatched);
    w.Pod(g_scratch);
    w.Vec(g_textures);
    w.Vec(g_kinds);
    w.Vec(g_bins);
    w.Pod(g_splats);
    w.Pod(g_ring);
    w.Pod(g_kept);
    w.Pod(g_pool);
    w.Pod(g_splat_id);
    w.Vec(std::vector<Live>(g_live.begin(), g_live.end()));
    w.Pod(g_manager);
    w.Pod(g_next);
    w.Pod(g_loaded);
    SaveCloudState(w);
}

void RestoreState(snapshot::Reader& r) {
    r.Pod(g_hit);
    r.Vec(g_last);
    r.Pod(g_unmatched);
    r.Pod(g_scratch);
    r.Vec(g_textures);
    r.Vec(g_kinds);
    r.Vec(g_bins);
    r.Pod(g_splats);
    r.Pod(g_ring);
    r.Pod(g_kept);
    r.Pod(g_pool);
    r.Pod(g_splat_id);
    std::vector<Live> live;
    r.Vec(live);
    g_live.assign(live.begin(), live.end());
    r.Pod(g_manager);
    r.Pod(g_next);
    r.Pod(g_loaded);
    RestoreCloudState(r);
    // the committed regions changed with the memory put back
    for (Region& g : g_regions) g = {};
    g_region_next = 0;
}

bool WorldPoint(X86Context& ctx, const float a[3], const float b[3], float point[3], float normal[3]) {
    if (!g_scratch) g_scratch = mem::AllocSystem(0x100, 16);
    Contact c;
    if (!g_scratch || !LineTest(ctx, V3{a[0], a[1], a[2]}, V3{b[0], b[1], b[2]}, c)) return false;
    const float p[3] = {c.point.x, c.point.y, c.point.z}, n[3] = {c.normal.x, c.normal.y, c.normal.z};
    std::memcpy(point, p, 12);
    std::memcpy(normal, n, 12);
    return true;
}

}  // namespace blood
