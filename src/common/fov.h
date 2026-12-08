#pragma once
#include <cstdint>

// Field of view (docs/input.md, "Field of view"). The game keeps each player's view as a horizontal half-angle in
// degrees (+0x538: 35 at the hip, less while aiming or through a scope) and hands it to the camera every frame. The fov
// setting changes only what the player's camera is given, never the game's own value, so the zoom logic, the AI and
// the weapons see the angles they always did.
namespace fov {

constexpr uint32_t kDefault = 70, kMin = 60, kMax = 120;  // horizontal degrees; 70 is the game's own (2 x 35)

extern uint32_t g_fov;  // fov in settings.toml

uint32_t Degrees();  // g_fov, within kMin..kMax

// the tangent of the half-angle the player's camera shows for the game's half-angle (degrees). The hip view (35)
// becomes the setting's; a scope at full zoom (5) stays as it was, and every view between moves smoothly between the
// two, so iron sights and scopes still zoom in from the wider view and a full-zoom scope looks as it did.
float ViewTan(float game_degrees);
// the other way round: the game's half-angle (degrees) whose view has this tangent
float GameDegrees(float view_tan);

}  // namespace fov
