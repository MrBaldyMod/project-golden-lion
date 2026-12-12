// Field of view: the mapping from the game's view half-angles to the ones the player's camera shows (fov.h). The camera
// setter 0x42790 is overridden in src/game/hooks.cpp for the player's cameras; mouse_look.cpp uses the same mapping for
// the scope's mouse speed and wheel zoom.
#include "fov.h"

#include <algorithm>
#include <chrono>
#include <cmath>

namespace fov {

uint32_t g_fov = kDefault;
bool g_fixed = true, g_fixed_guns_only = false;

namespace {
constexpr float kRadiansPerDegree = 3.14159265f / 180.0f;
constexpr float kGameHip = 35.0f;   // 0x136484
constexpr float kFullZoom = 5.0f;   // 0x12D968: a scope's narrowest view, kept as it is
}  // namespace

uint32_t Degrees() { return std::clamp(g_fov, kMin, kMax); }

float Shown(uint32_t player, bool cutscene, bool mounted) {
    bool fixed = g_fixed && (mounted || (cutscene && !g_fixed_guns_only));
    float target = float(fixed ? kDefault : Degrees());
    struct Eased {
        uint32_t player;
        float degrees;
        std::chrono::steady_clock::time_point at;
    };
    static Eased eased[4] = {};
    auto now = std::chrono::steady_clock::now();
    Eased* e = &eased[0];
    for (Eased& x : eased) {
        if (x.player == player) {
            e = &x;
            break;
        }
        if (x.at < e->at) e = &x;  // else the one longest unused
    }
    float dt = std::chrono::duration<float>(now - e->at).count();
    if (e->player != player || dt > 0.25f) {
        e->degrees = target;
    } else {
        constexpr float kTime = 0.1f;  // seconds; ~95% of the way in 0.3 s
        e->degrees += (target - e->degrees) * (1.0f - std::exp(-dt / kTime));
        if (std::fabs(target - e->degrees) < 0.05f) e->degrees = target;
    }
    e->player = player;
    e->at = now;
    return e->degrees;
}

// in tangents, the view is a straight line through (tan 5°, tan 5°) and (tan 35°, tan(fov / 2)); below 5° it is left
// alone. A straight line in tangents keeps each zoom's change on screen in proportion, and with the default it is the
// identity.
float ViewTan(float game_degrees) { return ViewTan(game_degrees, float(Degrees())); }

float ViewTan(float game_degrees, float d) {
    float t = std::tan(std::clamp(game_degrees, 0.5f, 85.0f) * kRadiansPerDegree);
    if (d == float(kDefault)) return t;
    float lo = std::tan(kFullZoom * kRadiansPerDegree), hip = std::tan(kGameHip * kRadiansPerDegree);
    if (t <= lo) return t;
    float want = std::tan(d * 0.5f * kRadiansPerDegree);
    return lo + (t - lo) * (want - lo) / (hip - lo);
}

float GameDegrees(float view_tan) {
    uint32_t d = Degrees();
    float lo = std::tan(kFullZoom * kRadiansPerDegree), hip = std::tan(kGameHip * kRadiansPerDegree);
    float t = view_tan;
    if (d != kDefault && t > lo) {
        float want = std::tan(float(d) * 0.5f * kRadiansPerDegree);
        t = lo + (t - lo) * (hip - lo) / (want - lo);
    }
    return std::atan(std::max(t, 0.0f)) / kRadiansPerDegree;
}

}  // namespace fov
