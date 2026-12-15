#pragma once
// Widescreen (docs/widescreen.md). The game draws a 640x480 4:3 frame only and never reads the console's widescreen
// flag. With the widescreen setting on a 3:2 or wider output, a frame that draws the 3D world in play is shown 16:9:
// the player's view is widened to fill it (Hor+, the vertical view kept) and the HUD and text are squeezed back to
// their shape in the middle 4:3. Menus and loading screens are stretched to the wide frame. Movies keep the 4:3
// shape with bars at the sides, as does everything with the setting off.
#include <cstdint>

namespace widescreen {

extern bool g_enabled;    // widescreen in settings.toml
extern bool g_hud_edges;  // hud_edges in settings.toml: the HUD's left and right pieces at the frame's sides

// before the renderer starts (GameInfo::init): the renderer extension that squeezes the 2D and picks the frame's shape
void Start();

// how much wider than 4:3 the player's view is drawn: 16:9 / 4:3 with widescreen on a 3:2 or wider output, else 1
float Widen();

// the game is in play (a player's camera set in the last half second, or paused): any thread
bool InPlay();

// the game thread set a player's camera (the camera setter's player calls, src/game/hooks.cpp): the game is in play
void CameraSet();

// the game's 4:3 picture (and its 2D, squeezed or not) in a w x h window as the frame is shown now
struct Rect {
    float x, y, w, h;
};
Rect Picture(float w, float h);

}  // namespace widescreen
