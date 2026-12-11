// Floor check: the player stuck on an "invisible pole" (the archway near the end of Seaside Stowaway, worse the higher
// the frame rate). The player's CommitUpdate (0x63DA0, vtable 0x1365C0 +0x24) guards against falling out of the level:
// a line from 0.4 m above the feet straight down (to z -1e30) must meet the world, or the move is undone (velocity
// zeroed, AttemptUpdate(0) puts the player back where the frame started). A hairline gap between floor triangles makes
// that line miss when the player's centre lands right over it, and the next frame takes the same step into it again,
// so the player stays put until the direction changes. Smaller steps (higher frame rates) land in a gap more often.
//
// The [[hook]] at 0x64014 runs right after the test (esi = its result, 1 = nothing below; ebx = the player). On a
// miss, lines a few centimetres around the centre are tried too; if any meets the world, the result becomes a hit and
// the move stands. With none, the game's guard stops the player as before (a real hole in the level).
// MOHF_FLOOR_CHECK=0 in the environment turns it off, for comparing.
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "core/log.h"
#include "cpu/x86_context.h"
#include "kernel/kernel.h"

namespace {

constexpr uint32_t kWorldNode = 0x2FC1A0;        // the world node; its virtual +0x30 (0) gives the world volume
constexpr uint32_t kLineVolume = 0x918C0;        // thiscall on 0x50 bytes (the line): a line volume
constexpr uint32_t kCollisionInit = 0x90050, kCollisionClear = 0x900F0;  // CCollision (0x20 bytes)
constexpr uint32_t kPassThru = 0x143E08;         // byte, CCDBObject::DisablePassThru; the game sets it for its test
constexpr uint32_t kPos = 0x240;                 // player: the position row of its matrix (+0x210)
constexpr float kAbove = 0.4f;                   // 0x1364A8: the line starts this far above the feet
constexpr float kBottom = -1e30f;                // 0xF149F2CA: and ends here
constexpr float kRadii[] = {0.04f, 0.12f};       // metres around the centre, 8 directions each
constexpr int kDirections = 8;

uint32_t g_scratch = 0;  // guest stack room made for the hook: the line (0x40), the line volume (0x50), the collision
int g_enabled = -1;      // -1 not read yet
#if MOHF_DEV
uint32_t g_logged = 0;
#endif

float F(uint32_t va) {
    float v;
    std::memcpy(&v, ::kernel::HostPtr(va), 4);
    return v;
}
void WF(uint32_t va, float v) { std::memcpy(::kernel::HostPtr(va), &v, 4); }

// the world test of the line (x, y, z) straight down, as the game makes it: true when it meets anything
bool Down(X86Context& ctx, float x, float y, float z) {
    uint32_t world = ::kernel::R32(kWorldNode);
    if (!world) return true;
    uint32_t line = g_scratch, vol = g_scratch + 0x40, col = g_scratch + 0xA0;
    std::memset(::kernel::HostPtr(line), 0, 0x40);
    const float v[3][3] = {{x, y, z}, {x, y, kBottom}, {0.0f, 0.0f, kBottom - z}};
    for (int r = 0; r < 3; r++)
        for (int k = 0; k < 3; k++) WF(line + r * 0x10 + k * 4, v[r][k]);
    uint32_t ecx = ctx.ecx;
    ctx.ecx = vol;
    ::kernel::CallGuest(ctx, kLineVolume, {line});
    ctx.ecx = col;
    ::kernel::CallGuest(ctx, kCollisionInit, {});
    ctx.ecx = world;
    uint32_t volume = ::kernel::CallGuest(ctx, ::kernel::R32(::kernel::R32(world) + 0x30), {0});
    bool hit = true;
    if (volume) {
        uint8_t* flag = static_cast<uint8_t*>(::kernel::HostPtr(kPassThru));
        uint8_t saved = *flag;
        *flag = 1;
        ctx.ecx = volume;
        hit = ::kernel::CallGuest(ctx, ::kernel::R32(::kernel::R32(volume) + 0x24), {vol, col, 0}) != 1;
        *flag = saved;
        ctx.ecx = col;
        ::kernel::CallGuest(ctx, kCollisionClear, {});
    }
    ctx.ecx = ecx;
    return hit;
}

}  // namespace

// player CommitUpdate (0x63DA0), 0x64014: cmp esi, 1 (the floor test's result; ebx = the player)
void MohfFloorCheck(X86Context& ctx, uint8_t* base) {
    (void)base;
    if (ctx.esi != 1) return;
    if (g_enabled < 0) {
        const char* env = std::getenv("MOHF_FLOOR_CHECK");
        g_enabled = !(env && env[0] == '0');
        if (!g_enabled) LOGR("floor check: off (MOHF_FLOOR_CHECK=0)");
    }
    if (!g_enabled) return;
    float x = F(ctx.ebx + kPos), y = F(ctx.ebx + kPos + 4), z = F(ctx.ebx + kPos + 8) + kAbove;
    // room below the function's locals for the line, volume and collision; the calls push below that (nothing is kept
    // between hooks, so nothing for the quick save)
    uint32_t esp = ctx.esp;
    ctx.esp = (esp - 0x100) & ~0xFu;
    g_scratch = ctx.esp;
    float found = 0.0f;
    for (float r : kRadii) {
        for (int i = 0; i < kDirections && found == 0.0f; i++) {
            float a = 6.28318531f * float(i) / float(kDirections);
            if (Down(ctx, x + r * std::cos(a), y + r * std::sin(a), z)) found = r;
        }
        if (found != 0.0f) break;
    }
    ctx.esp = esp;
    if (found != 0.0f) {
        ctx.esi = 3;  // a hit: the move stands
#if MOHF_DEV
        if (g_logged++ < 200)
            LOGR("floor check: no floor under the player at %.3f %.3f %.3f, found %.0f cm away; move kept", x, y,
                 z - kAbove, found * 100.0f);
#endif
        return;
    }
#if MOHF_DEV
    if (g_logged++ < 200)
        LOGR("floor check: no floor under the player at %.3f %.3f %.3f, none within %.0f cm; stopped (the game's guard)",
             x, y, z - kAbove, kRadii[1] * 100.0f);
#endif
}
