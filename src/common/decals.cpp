// Bullet decals (docs/blood.md, M11).
//
// CBulletDecalManager (0x19A3E8) keeps 13 bins of 0x80 bytes from +0x40, one texture each. A decal is 0x68 bytes: four
// 24-byte vertices (position, colour, UV), the bin's next decal at +0x60. Each bin's draw (0x45260, thiscall, two
// arguments) sets the bin's texture (0x4ACE0 on bin +0x28, the second argument), the display's states (0x9AB60),
// render states 0x40304 = 1 and 0x4035C = 0 (shadowed at 0xEBACC, 0xEBAE0), then calls
// DrawVerticesUP(QUADLIST, 4, decal, 24) for each decal in the bin's list (+0x20), and puts 0x4035C back to 1.
// With 512 decals that was 512 draws a frame, each through the device lock, a push-buffer walk, the UP ring and a
// backend draw. Here the bin's decals are copied into one buffer and drawn as one quad list with the same states.
//
// The limit: Init (0x453D0) points the list (+0x6C0) at a static array of 512 (0x19AAC0) and sets it up (0x45340:
// each vertex's colour white and its UV). The slot helper (0x44DF0) hands out entries in order and past 512 takes
// back the oldest (count & 0x1FF), unlinking it from its bin (0x44CD0, thiscall on the bin, the decal). Both are
// replaced to use an array of max_decals in the system region; nothing else uses the array's address.
// The level's decal.crp (+0x6C8, its table at +8) gives each type a size, a scale range and a rotation range: a decal
// is spun by a random angle in +-rotation (0x55890, degrees into 0x54450), so a small range barely turns them.
#include "decals.h"

#include <atomic>
#include <cstdlib>
#include <cstring>

#include "core/log.h"
#include "core/snapshot.h"
#include "cpu/x86_context.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

namespace decals {
namespace {

constexpr uint32_t kSetTexture = 0x4ACE0;       // thiscall on bin +0x28 (arg, 0, 0)
constexpr uint32_t kDisplayStates = 0x9AB60;    // thiscall, ecx = the display 0x2EAA00
constexpr uint32_t kDisplay = 0x2EAA00;
constexpr uint32_t kSetRenderState = 0xDC350;   // D3DDevice_SetRenderState_Simple: ecx = method, edx = value
constexpr uint32_t kDrawVerticesUP = 0xDEA90;   // stdcall (primitive, vertex count, vertices, stride)
constexpr uint32_t kStateA = 0x40304, kStateB = 0x4035C;
constexpr uint32_t kShadowA = 0xEBACC, kShadowB = 0xEBAE0;
constexpr uint32_t kQuadList = 8;
constexpr uint32_t kStride = 24, kDecalBytes = 4 * kStride;  // the vertices of one decal
constexpr uint32_t kNext = 0x60, kHead = 0x20;
constexpr uint32_t kMaxPerDraw = 8192;          // 768 KB of vertices, inside the UP ring's 2 MB half
constexpr uint32_t kMaxWalk = 1u << 16;         // a list longer than this is taken as broken

constexpr uint32_t kManager = 0x19A3E8;
constexpr uint32_t kList = 0x6C0, kCount = 0x6C4, kCrp = 0x6C8;
constexpr uint32_t kBins = 0x40, kBinBytes = 0x80, kBinOf = 0x64, kUnlink = 0x44CD0;
constexpr uint32_t kDecal = 0x68;

uint32_t g_buffer = 0, g_capacity = 0;  // guest memory (system region), in decals
uint32_t g_array = 0, g_slots = 0;      // the decal array and its size, once made

// the level's decal.crp table once per level: what the game spins and scales its decals by
void LogTable() {
    static uint32_t logged = 0;
    uint32_t crp = ::kernel::R32(kManager + kCrp);
    if (!crp || crp == logged) return;
    logged = crp;
    uint32_t table = ::kernel::R32(crp + 8);
    if (!table) return;
    uint32_t n = ::kernel::R32(table + 4);
    LOGR("decals: decal.crp has %u types (width, height, scale min-max, rotation +-)", n);
    auto f = [](uint32_t va) {
        float v;
        std::memcpy(&v, ::kernel::HostPtr(va), 4);
        return v;
    };
    for (uint32_t i = 0; i < n && i < 32; i++) {
        uint32_t e = table + i * 0x30;
        LOGR("decals:   type %2u: %.3f x %.3f, scale %.3f-%.3f, rotation %.1f", i, f(e + 0x14), f(e + 0x1C),
             f(e + 0x24), f(e + 0x2C), f(e + 0x34));
    }
}

bool Unbatched() {
    static const bool off = [] {
        const char* v = std::getenv("MOHF_DECALS_UNBATCHED");
        bool r = v && *v && *v != '0';
        if (r) LOGR("decals: MOHF_DECALS_UNBATCHED set, the game draws each decal on its own");
        return r;
    }();
    return off;
}

void SetState(X86Context& ctx, uint32_t method, uint32_t value) {
    uint32_t ecx = ctx.ecx, edx = ctx.edx;
    ctx.ecx = method;
    ctx.edx = value;
    ::kernel::CallGuest(ctx, kSetRenderState, {});
    ctx.ecx = ecx;
    ctx.edx = edx;
}

void Draw(X86Context& ctx, uint32_t count) {
    if (count) ::kernel::CallGuest(ctx, kDrawVerticesUP, {kQuadList, 4 * count, g_buffer, kStride});
}

bool Reserve(uint32_t count) {
    if (count <= g_capacity) return true;
    uint32_t want = g_capacity ? g_capacity : 512;
    while (want < count) want *= 2;
    uint32_t va = mem::AllocSystem(want * kDecalBytes);
    if (!va) {
        LOG_FIRST(4, "decals: no memory for %u decals", want);
        return false;
    }
    if (g_buffer) mem::FreeSystem(g_buffer);
    g_buffer = va;
    g_capacity = want;
    return true;
}

}  // namespace

uint32_t g_max = kDefaultMax;

uint32_t Wanted() { return g_max < kMinMax ? kMinMax : g_max > kMaxMax ? kMaxMax : g_max; }

void InitArray() {
    if (!g_array) {
        uint32_t n = Wanted();
        g_array = mem::AllocSystem(n * kDecal);
        if (g_array) {
            g_slots = n;
            LOGR("decals: room for %u decals (%u KB of the system region)", n, n * kDecal / 1024);
        } else {
            LOGR("decals: no memory for %u decals, keeping the game's 512", n);
            g_array = 0x19AAC0;
            g_slots = 512;
        }
    }
    ::kernel::W32(kManager + kList, g_array);
    // as 0x45340: colour white (-1) and the UVs (0,0) (1,0) (1,1) (0,1) of each vertex
    constexpr uint32_t kOne = 0x3F800000, kWhite = 0xFFFFFFFF;
    for (uint32_t i = 0; i < g_slots; i++) {
        uint32_t d = g_array + i * kDecal;
        const uint32_t uv[4][2] = {{0, 0}, {kOne, 0}, {kOne, kOne}, {0, kOne}};
        for (uint32_t v = 0; v < 4; v++) {
            ::kernel::W32(d + v * kStride + 0x0C, kWhite);
            ::kernel::W32(d + v * kStride + 0x10, uv[v][0]);
            ::kernel::W32(d + v * kStride + 0x14, uv[v][1]);
        }
    }
}

uint32_t Slots() { return g_slots; }

void SaveState(snapshot::Writer& w) {
    w.Pod(g_buffer);
    w.Pod(g_capacity);
    w.Pod(g_array);
    w.Pod(g_slots);
}

void RestoreState(snapshot::Reader& r) {
    r.Pod(g_buffer);
    r.Pod(g_capacity);
    r.Pod(g_array);
    r.Pod(g_slots);
}

void Resize() {
    if (!g_array || g_array == 0x19AAC0 || Wanted() == g_slots) return;
    // the manager's Reset has emptied every bin and zeroed the count: nothing points into the old array now
    uint32_t old = g_array, slots = g_slots;
    g_array = 0;
    g_slots = 0;
    InitArray();
    if (g_array == 0x19AAC0) {  // no memory for the new size: keep the old array
        g_array = old;
        g_slots = slots;
        ::kernel::W32(kManager + kList, g_array);
        return;
    }
    mem::FreeSystem(old);
}

void DrawEarly() {
    // the render list (CRenderList, [0x1A7AC0]): root bins from +0x18, linked through bin +4 (previous) and +8 (next),
    // kept sorted by the priority at bin +0x18 (0x71850 inserts a bin before the first with a higher one). Priorities
    // seen: 0 sky, 1 level geometry, 2 soldiers, 3 the level's see-through surfaces, 4 shadows, 5 decals, 6+ particles
    // and sprites.
    constexpr uint32_t kList = 0x1A7AC0, kBin = 0x19A3E8 + 0x24, kPrev = 4, kNext = 8, kPriority = 0x18;
    constexpr int32_t kEarly = 1;
    uint32_t list = ::kernel::R32(kList);
    if (!list) return;
    auto prio = [](uint32_t b) { return int32_t(::kernel::R32(b + kPriority)); };
    // in the list at all?
    bool found = false;
    uint32_t n = 0;
    for (uint32_t b = ::kernel::R32(list + 0x18); b && n < 1000; b = ::kernel::R32(b + kNext), n++)
        if (b == kBin) found = true;
    if (!found) return;
    // already right after the last bin of priority <= kEarly?
    uint32_t prev = ::kernel::R32(kBin + kPrev);
    uint32_t next = ::kernel::R32(kBin + kNext);
    if (prio(kBin) == kEarly && (!prev || prio(prev) <= kEarly) && (!next || prio(next) > kEarly)) return;
    // unlink
    if (prev) ::kernel::W32(prev + kNext, next);
    else ::kernel::W32(list + 0x18, next);
    if (next) ::kernel::W32(next + kPrev, prev);
    // insert before the first bin of a higher priority
    ::kernel::W32(kBin + kPriority, uint32_t(kEarly));
    uint32_t at = ::kernel::R32(list + 0x18), last = 0;
    while (at && prio(at) <= kEarly) {
        last = at;
        at = ::kernel::R32(at + kNext);
    }
    ::kernel::W32(kBin + kPrev, last);
    ::kernel::W32(kBin + kNext, at);
    if (last) ::kernel::W32(last + kNext, kBin);
    else ::kernel::W32(list + 0x18, kBin);
    if (at) ::kernel::W32(at + kPrev, kBin);
    LOGR("decals: drawn after the level's geometry, before the soldiers (before bin %08X, priority %d)", at,
         at ? prio(at) : -1);
}

uint32_t NextSlot(X86Context& ctx, uint32_t manager) {
    if (!g_slots) InitArray();
    uint32_t count = ::kernel::R32(manager + kCount);
    uint32_t list = ::kernel::R32(manager + kList);
    ::kernel::W32(manager + kCount, count + 1);
    if (count < g_slots) return list + count * kDecal;
    uint32_t d = list + (count % g_slots) * kDecal;
    uint32_t ecx = ctx.ecx;
    ctx.ecx = manager + kBins + ::kernel::R32(d + kBinOf) * kBinBytes;
    ::kernel::CallGuest(ctx, kUnlink, {d});
    ctx.ecx = ecx;
    return d;
}

void Setup(X86Context& ctx) {
    // thiscall on the node in the game (unused); its two stack arguments are overwritten and handed to SetTransform
    // (stdcall, two), which it jumps to
    constexpr uint32_t kNodeSetup = 0x45300;
    ::kernel::CallGuest(ctx, kNodeSetup, {0, 0});
}

bool DrawBin(X86Context& ctx, uint32_t bin, uint32_t arg) {
    LogTable();
    if (Unbatched()) return false;
    uint32_t ecx = ctx.ecx;
    ctx.ecx = bin + 0x28;
    ::kernel::CallGuest(ctx, kSetTexture, {arg, 0, 0});
    ctx.ecx = kDisplay;
    ::kernel::CallGuest(ctx, kDisplayStates, {});
    ctx.ecx = ecx;
    SetState(ctx, kStateA, 1);
    ::kernel::W32(kShadowA, 1);
    SetState(ctx, kStateB, 0);
    ::kernel::W32(kShadowB, 0);

    // count first, so the buffer is reserved once
    uint32_t total = 0;
    for (uint32_t d = ::kernel::R32(bin + kHead); d && total < kMaxWalk; d = ::kernel::R32(d + kNext)) total++;
    if (total && Reserve(total < kMaxPerDraw ? total : kMaxPerDraw)) {
        uint32_t n = 0;
        uint32_t walked = 0;
        for (uint32_t d = ::kernel::R32(bin + kHead); d && walked < kMaxWalk; d = ::kernel::R32(d + kNext), walked++) {
            std::memcpy(::kernel::HostPtr(g_buffer + n * kDecalBytes), ::kernel::HostPtr(d), kDecalBytes);
            if (++n == kMaxPerDraw) {
                Draw(ctx, n);
                n = 0;
            }
        }
        Draw(ctx, n);
        LOG_FIRST(1, "decals: batched draw, %u decals in one bin's draw", total);
    }

    SetState(ctx, kStateB, 1);
    ::kernel::W32(kShadowB, 1);
    return true;
}

}  // namespace decals
