// Field of view: the mapping from the game's view half-angles to the ones the player's camera shows (fov.h). The camera
// setter 0x42790 is overridden in src/game/hooks.cpp for the player's cameras; mouse_look.cpp uses the same mapping for
// the scope's mouse speed and wheel zoom.
#include "fov.h"

#include <algorithm>
#include <cmath>

namespace fov {

uint32_t g_fov = kDefault;

namespace {
constexpr float kRadiansPerDegree = 3.14159265f / 180.0f;
constexpr float kGameHip = 35.0f;   // 0x136484
constexpr float kFullZoom = 5.0f;   // 0x12D968: a scope's narrowest view, kept as it is
}  // namespace

uint32_t Degrees() { return std::clamp(g_fov, kMin, kMax); }

// in tangents, the view is a straight line through (tan 5°, tan 5°) and (tan 35°, tan(fov / 2)); below 5° it is left
// alone. A straight line in tangents keeps each zoom's change on screen in proportion, and with the default it is the
// identity.
float ViewTan(float game_degrees) {
    float t = std::tan(std::clamp(game_degrees, 0.5f, 85.0f) * kRadiansPerDegree);
    uint32_t d = Degrees();
    if (d == kDefault) return t;
    float lo = std::tan(kFullZoom * kRadiansPerDegree), hip = std::tan(kGameHip * kRadiansPerDegree);
    if (t <= lo) return t;
    float want = std::tan(float(d) * 0.5f * kRadiansPerDegree);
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
