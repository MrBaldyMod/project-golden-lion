// Frame rates above 60 in play (docs/frame_rate.md).
//
// The frame loops (0xA9050-0xA9380) call the frame clock (0xA96C0) after each present and set the global delta
// [0x1562CC] = ticks * [0x2EAAF0] (1 on NTSC). The gameplay frame (0xA8230) hands the delta on as a float to the input,
// scripts, scene, HUD and sound, and as whole ticks (truncated) to the level timer and the pause screen. The scene
// update steps physics in slices of at least 1/64 tick, so fractional deltas work there; the places below truncated
// the delta to whole ticks and are given whole ticks with a remainder instead (Whole), only in fine frames:
//   0xA8474  level timer (0x79DE0, the shell's play time +0x150)
//   0xA854E  pause screen update and draw (0x71130, 0x71790)
//   0x6EC6E  thrown object (grenade) fuse, +0x2D0 (float) less whole ticks while +0x314 is set
//   0x6DE04  tank AI: path node refresh countdown +0x7E8 (60 ticks)
//   0x5DDB5  player landing sounds countdown +0x73C (1 or 10 ticks), rounded rather than truncated
//   0x74C3B  scene collision exclusions (scene +0x118, 12-byte entries, float countdown at +8)
//   0x432A5  dynamic light animation frames +0x94 (a one-shot light, e.g. an explosion's flash, frees itself at the end)
// Without them the fuse, the countdowns and the pause screen's fades stood still at frames shorter than a tick.
// Also here: the typed mission text's pace (TypeStamp, 0x87C30/0x87DE0 overrides in src/game/hooks.cpp) and the
// refire time after a shot (0x99596), and air control (0x62F58/0x62F82). The animation blend weight step (0x39FD0) is overridden in hooks.cpp.
#include "frame_rate.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <unordered_map>

#include "app/app.h"
#include "core/log.h"
#include "cpu/x86_context.h"

namespace framerate {
namespace {

using Clock = std::chrono::steady_clock;

constexpr uint32_t kDelta = 0x1562CC;       // float: the frame's delta in ticks
constexpr uint32_t kDeltaScale = 0x2EAAF0;  // float: ticks to delta (1 NTSC, 1.2 PAL)
constexpr uint32_t kMenuFps = 60;           // outside play
constexpr double kMaxTicks = 6.0;           // the game's own limit on a frame's delta (0x1399C4)
constexpr double kMinTicks = 60.0 / 1000.0;  // unlocked: at most 1000 frames a second (the scene stops below 1/64)

Clock::time_point g_last = Clock::now();
double g_carry = 0;        // whole-tick frames: the rounding's remainder, -0.5..0.5; fine frames: 0..1
float g_ticks = 1;         // this frame's ticks
bool g_fine = false;       // decided at the clock, for the frame that follows
bool g_play = false;       // the gameplay frame ran since the clock's last call
bool g_play_shown = false;  // ... since the last present

std::unordered_map<uint64_t, double> g_whole;  // Whole: remainders by key

// timing log (MOHF_TIMING=1): once a second
struct {
    bool on = std::getenv("MOHF_TIMING") != nullptr;
    Clock::time_point since = Clock::now();
    uint32_t frames = 0, whole = 0;
    double ticks = 0;
} g_log;

bool AboveConsole() {
    uint32_t cap = app::Get().fps_cap;
    return cap == 0 || cap == app::kFpsCapRefresh || cap > 60;
}

void Wait(Clock::time_point until) {
    while (Clock::now() + std::chrono::milliseconds(2) < until) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    while (Clock::now() < until) std::this_thread::yield();
}

double TicksSince(Clock::time_point t, Clock::time_point now) {
    return std::chrono::duration<double>(now - t).count() * 60.0;
}

Clock::time_point After(Clock::time_point t, double ticks) {
    return t + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(ticks / 60.0));
}

void Log(uint32_t n) {
    if (!g_log.on) return;
    g_log.frames++;
    g_log.whole += n;
    g_log.ticks += g_ticks;
    auto now = Clock::now();
    double s = std::chrono::duration<double>(now - g_log.since).count();
    if (s < 1.0) return;
    LOGR("timing: %.1f fps, %.2f ticks/s (whole %.1f/s), %s", g_log.frames / s, g_log.ticks / s, g_log.whole / s,
         g_fine ? "fine" : "whole ticks");
    g_log.since = now;
    g_log.frames = g_log.whole = 0;
    g_log.ticks = 0;
}

float ReadFloat(uint8_t* base, uint32_t va) {
    float f;
    std::memcpy(&f, base + va, 4);
    return f;
}

void WriteFloat(uint8_t* base, uint32_t va, float f) { std::memcpy(base + va, &f, 4); }

uint32_t Read32(uint8_t* base, uint32_t va) {
    uint32_t v;
    std::memcpy(&v, base + va, 4);
    return v;
}

}  // namespace

uint32_t ClockTicks() {
    bool fine = g_play && AboveConsole();
    g_play = false;
    if (fine != g_fine) {
        g_fine = fine;
        g_carry = 0;
    }
    auto now = Clock::now();
    double ticks = TicksSince(g_last, now);
    uint32_t n;
    if (fine) {
        // the real time since the last frame, at most 1000 frames a second
        if (ticks < kMinTicks) {
            Wait(After(g_last, kMinTicks));
            now = Clock::now();
            ticks = TicksSince(g_last, now);
        }
        g_last = now;
        ticks = std::min(ticks, kMaxTicks);
        g_ticks = float(ticks);
        g_carry += ticks;
        n = uint32_t(g_carry);
        g_carry -= n;
    } else {
        // whole ticks, the remainder carried: a 60 FPS frame is exactly one. Never 0: a frame under half a tick
        // waits for it, which keeps the game at 60 or less, as the console's wait for a blank did
        ticks += g_carry;
        if (ticks < 0.5) {
            Wait(After(now, 0.5 - ticks));
            now = Clock::now();
            ticks = g_carry + TicksSince(g_last, now);
        }
        g_last = now;
        n = uint32_t(std::max(1.0, std::floor(ticks + 0.5)));
        g_carry = std::clamp(ticks - n, -0.5, 0.5);
        g_ticks = float(n);
    }
    Log(n);
    return n;
}

float FaderTicks() { return g_ticks; }

bool Fine() { return g_fine; }

void GameFrame(uint8_t* base) {
    g_play = g_play_shown = true;
    if (g_fine) WriteFloat(base, kDelta, g_ticks * ReadFloat(base, kDeltaScale));
}

void Presenting() {
    app::LimitFps(g_play_shown ? 0 : kMenuFps);
    g_play_shown = false;
}

uint32_t Whole(uint64_t key, float dt) {
    if (!(dt > 0)) return 0;
    if (g_whole.size() > 8192) g_whole.clear();  // objects come and go; a lost remainder is under a tick
    double& r = g_whole[key];
    r += std::min(double(dt), kMaxTicks);
    if (r < 1.0) return 0;
    uint32_t n = uint32_t(r);
    r -= n;
    return n;
}

void Borrow(uint64_t key) { g_whole[key] -= 1.0; }

void TypeStamp(X86Context& ctx, uint8_t* base, Site site, uint32_t timer, void (*original)(X86Context&, uint8_t*)) {
    if (!g_fine) return original(ctx, base);
    // the console: 1/60 s added each frame until past 0.028, then a character on the next frame (which adds
    // nothing): one every 3 ticks. Given whole ticks, a frame with none adds nothing and must not type either
    uint32_t arg = ctx.esp + 4;
    float dt = ReadFloat(base, arg), since = ReadFloat(base, timer);
    uint32_t n = Whole(Key(site, 0), dt);
    bool hold = n == 0 && since > 0.028f;
    WriteFloat(base, arg, float(n));
    if (hold) WriteFloat(base, timer, 0.0f);
    original(ctx, base);
    if (hold) WriteFloat(base, timer, since);
    WriteFloat(base, arg, dt);
}

}  // namespace framerate

// [[hook]]s in config/game.toml, each right after the game truncated a delta to whole ticks (eax): whole ticks with a
// remainder instead, in fine frames only
namespace {

using namespace framerate;

void Replace(X86Context& ctx, uint8_t* base, Site site, uint32_t object, uint32_t dt_at) {
    if (!framerate::Fine()) return;
    ctx.eax = framerate::Whole(Key(site, object), framerate::ReadFloat(base, dt_at));
}

}  // namespace

// gameplay frame, 0xA8474: the level timer's ticks (the delta at [esp+0xC])
void MohfLevelTimerTicks(X86Context& ctx, uint8_t* base) { Replace(ctx, base, kLevelTimer, 0, ctx.esp + 0xC); }

// gameplay frame, 0xA854E: the pause screen's ticks (the delta at [esp+0xC])
void MohfPauseTicks(X86Context& ctx, uint8_t* base) { Replace(ctx, base, kPause, 0, ctx.esp + 0xC); }

// thrown object's begin update (0x6EBD0), 0x6EC6E: its fuse (esi = the object, the delta at [ebp+8])
void MohfFuseTicks(X86Context& ctx, uint8_t* base) { Replace(ctx, base, kFuse, ctx.esi, ctx.ebp + 8); }

// tank's AI update (0x6DDB0), 0x6DE04: its path node countdown (esi = the tank, the delta at [esp+0xC])
void MohfTankTicks(X86Context& ctx, uint8_t* base) { Replace(ctx, base, kTank, ctx.esi, ctx.esp + 0xC); }

// player's sounds (0x5DC90), 0x5DDB5: the landing sounds' countdown, which took (int)(delta + 0.5) (esi = the
// player, the delta at [ebp+0x14])
void MohfLandingTicks(X86Context& ctx, uint8_t* base) { Replace(ctx, base, kLanding, ctx.esi, ctx.ebp + 0x14); }

// scene update (0x74B30), 0x74C3B: a collision exclusion's countdown (edi = the entry: two objects, the countdown;
// keyed by the two objects, as entries move down when one before them goes; the delta at [esp+0x48])
void MohfExclusionTicks(X86Context& ctx, uint8_t* base) {
    uint32_t a = framerate::Read32(base, ctx.edi), b = framerate::Read32(base, ctx.edi + 4);
    Replace(ctx, base, kExclusion, a * 31 + b, ctx.esp + 0x48);
}

// dynamic light update (0x43290, thiscall (delta); vtable 0x12F9B8), 0x432A5: its animation's frame steps (esi = the
// light, the delta at [ebp+8]). A one-shot light (explosion flash) frees itself at its last frame; at 0 steps a frame it
// stayed in the level for good
void MohfLightTicks(X86Context& ctx, uint8_t* base) { Replace(ctx, base, kLight, ctx.esi, ctx.ebp + 8); }

// weapon update (0x99400, thiscall (delta, ...)), 0x99596: the weapon has just fired (0x98B50 added its refire delay
// to the timer +0x2D4). The firing frame's delta is never taken off the timer, so a shot takes the delay plus one
// frame: one tick at 60 FPS, less above. Add the rest of a tick, so automatic weapons fire at the console's rate
// (esi = the weapon, the delta at [ebp+8])
void MohfRefireTime(X86Context& ctx, uint8_t* base) {
    if (!framerate::Fine()) return;
    float dt = framerate::ReadFloat(base, ctx.ebp + 8);
    if (!(dt < 1.0f)) return;
    uint32_t timer = ctx.esi + 0x2D4;
    framerate::WriteFloat(base, timer, framerate::ReadFloat(base, timer) + (1.0f - std::max(dt, 0.0f)));
}

// player controller (0x61B70, thiscall (delta, ...)), in the air: the move (+0x90 strafe, +0x94 forward) gains a fixed
// step each frame (input x 0.0918 x 0.1, 0x62F58-0x62F7C) before its length is held to 0.0918, so above 60 FPS air
// control was quicker (four times at 240). The step is scaled by the frame's ticks: saved at 0x62F58, rescaled at
// 0x62F82, before the length limit (ebx = the player, the delta at [ebp+8])
namespace {
float g_air_move[2];
}

void MohfAirControlBefore(X86Context& ctx, uint8_t* base) {
    g_air_move[0] = framerate::ReadFloat(base, ctx.ebx + 0x90);
    g_air_move[1] = framerate::ReadFloat(base, ctx.ebx + 0x94);
}

void MohfAirControl(X86Context& ctx, uint8_t* base) {
    if (!framerate::Fine()) return;
    float dt = std::clamp(framerate::ReadFloat(base, ctx.ebp + 8), 0.0f, 6.0f);
    for (int i = 0; i < 2; i++) {
        uint32_t at = ctx.ebx + 0x90 + 4 * i;
        float now = framerate::ReadFloat(base, at);
        framerate::WriteFloat(base, at, g_air_move[i] + (now - g_air_move[i]) * dt);
    }
}
