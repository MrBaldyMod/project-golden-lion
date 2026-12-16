// Peeking over and under cover, eased (docs/input.md "Peeking").
//
// The player controller (0x61B70, thiscall (delta, ...); ebx = the player) sets the eye height's speed +0x3F0 each
// frame, unless a crouch or stand is under way (+0x4E5 bit 2):
// - crouched (+0x4E5 bit 0): 0x5DBE0(peek), standing and able to crouch (+0x4E7 bit 4): 0x5DC30(peek); peek is the
//   move stick's forward axis while aiming, 0 otherwise. Both store (target - height +0x3E4) / 0.1 x 0.0417, a frame's
//   step: the target lies between the crouched (0 or 0.7) and standing (1.1) heights by peek.
// - 0x623A0-0x62414: the step held to the stand-crouch range / 15 ([0x1B8DC0], [0x1B8DC8] when [0x1B9635]) and
//   divided by the delta; the height then gains speed x delta (0x5F43F). So the eye goes 42% of the way a frame.
// Hooks: 0x623A0 (MohfPeekBefore) works out the target from the step and an eased step toward it (a critically damped
// spring, as Unity's SmoothDamp, in ticks); 0x6240B (MohfPeek), after the game's limit, puts the eased step in its
// place, which the game then divides by the delta.
#include "peek.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include "cpu/x86_context.h"

namespace peek {

uint32_t g_time_ms = 150;

}  // namespace peek

namespace {

constexpr uint32_t kHeight = 0x3E4;      // float: the eye height
constexpr uint32_t kSpeed = 0x3F0;       // float: its speed, set by the controller as a frame's step
constexpr uint32_t kFlags5 = 0x4E5;      // bit 0 crouched, bit 1 crouching or standing up
constexpr uint32_t kFlags7 = 0x4E7;      // bit 4 can crouch
constexpr uint32_t kAltHeights = 0x1B9635;  // byte: crouched height 0.7 (the stand-crouch limit at 0x1B8DC8)
constexpr uint32_t kLimit = 0x1B8DC0, kLimitAlt = 0x1B8DC8;  // float: the stand-crouch range / 15
constexpr double kGain = 0.0417083762586116 / 0.1;  // the step's share of the way (0x13648C / 0x136490)

float ReadFloat(uint8_t* base, uint32_t va) {
    float f;
    std::memcpy(&f, base + va, 4);
    return f;
}

void WriteFloat(uint8_t* base, uint32_t va, float f) { std::memcpy(base + va, &f, 4); }

struct {
    uint32_t player = 0;
    double velocity = 0;  // height per tick
    float expected = 0;   // the height the last eased step leads to
    bool pending = false;
    float step = 0;
} g;

}  // namespace

void MohfPeekBefore(X86Context& ctx, uint8_t* base) {
    g.pending = false;
    if (peek::g_time_ms == 0) return;
    uint32_t p = ctx.ebx;
    bool crouched = base[p + kFlags5] & 1;
    if (!crouched && !(base[p + kFlags7] & 0x10)) return;  // neither ran: the speed is left as it was

    float height = ReadFloat(base, p + kHeight);
    double target = height + ReadFloat(base, p + kSpeed) / kGain;
    float dt = std::clamp(ReadFloat(base, ctx.ebp + 8), 0.0f, 6.0f);
    if (!(dt > 0)) return;

    // a new player, or the height moved by other means (crouch, stand, collision, quick load): start from rest
    if (p != g.player || std::fabs(height - g.expected) > 1e-3f) g.velocity = 0;
    g.player = p;

    double range = 15.0 * ReadFloat(base, base[kAltHeights] ? kLimitAlt : kLimit);
    double smooth = std::max(peek::g_time_ms * 0.06, 0.5);  // ticks
    double max_speed = range / (2.0 * smooth);              // the full range in at least twice the ease time

    // SmoothDamp
    double omega = 2.0 / smooth, x = omega * dt;
    double decay = 1.0 / (1.0 + x + 0.48 * x * x + 0.235 * x * x * x);
    double change = height - target;
    double max_change = max_speed * smooth;
    change = std::clamp(change, -max_change, max_change);
    double goal = height - change;
    double temp = (g.velocity + omega * change) * dt;
    g.velocity = (g.velocity - omega * temp) * decay;
    double out = goal + (change + temp) * decay;
    if ((target - height > 0) == (out > target)) {  // no overshoot
        out = target;
        g.velocity = 0;
    }

    g.step = float(out - height);
    g.expected = height + g.step;
    g.pending = true;
}

void MohfPeek(X86Context& ctx, uint8_t* base) {
    if (!g.pending || ctx.ebx != g.player) return;
    g.pending = false;
    WriteFloat(base, ctx.ebx + kSpeed, g.step);
}
