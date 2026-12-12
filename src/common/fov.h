#pragma once
#include <cstdint>

// Field of view (docs/input.md, "Field of view"). The game keeps each player's view as a horizontal half-angle in
// degrees (+0x538: 35 at the hip, less while aiming or through a scope) and hands it to the camera every frame. The fov
// setting changes only what the player's camera is given, never the game's own value, so the zoom logic, the AI and
// the weapons see the angles they always did.
namespace fov {

constexpr uint32_t kDefault = 70, kMin = 60, kMax = 120;  // horizontal degrees; 70 is the game's own (2 x 35)

extern uint32_t g_fov;  // fov in settings.toml
// fixed_fov: cutscenes and mounted guns show the game's own 70, then the setting again, easing between the two;
// fixed_fov_guns_only: only mounted guns (no effect while fixed_fov is off)
extern bool g_fixed, g_fixed_guns_only;

uint32_t Degrees();  // g_fov, within kMin..kMax
// the degrees a player's camera shows: kDefault while fixed_fov applies (cutscene: the player has no control of the
// view; mounted: the player is on a mounted gun), else Degrees(). A change eases over about a third of a second;
// player keys the easing (one per player), and after a gap in the calls (a load) the view jumps straight there.
float Shown(uint32_t player, bool cutscene, bool mounted);

// the tangent of the half-angle the player's camera shows for the game's half-angle (degrees). The hip view (35)
// becomes the setting's; a scope at full zoom (5) stays as it was, and every view between moves smoothly between the
// two, so iron sights and scopes still zoom in from the wider view and a full-zoom scope looks as it did.
// degrees: the fov shown (Shown()), Degrees() by default.
float ViewTan(float game_degrees);
float ViewTan(float game_degrees, float degrees);
// the other way round: the game's half-angle (degrees) whose view has this tangent
float GameDegrees(float view_tan);

}  // namespace fov
