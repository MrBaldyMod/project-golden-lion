#pragma once

// The on-screen frame rate (PC Options > Display > FPS counter, Metrics location): frames a second and the frame
// time, in a small box at a top corner of the window. In every build; the dev build's overlay moves below it.
namespace fpsdisplay {

extern bool g_enabled;    // show_fps in settings.toml
extern bool g_top_right;  // fps_top_right in settings.toml: the top right corner, else the top left (the level stats too)

void Ui(double fps);  // each frame, with the renderer's frames a second (counted over half a second)
float End();          // where the box ends, in either corner; 0 when it is not there (the level stats go below)
float Bottom();       // where the boxes (this and the level stats) end in the top left corner, 0 when none is there

}  // namespace fpsdisplay
