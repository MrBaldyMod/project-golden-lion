#pragma once
#include <cstdint>

#include "cpu/x86_ops.h"

// The mouse in the game's menus (docs/menu_mouse.md): a pointer drawn over the front end and the pause screen,
// hidden in play, during movies and while the keyboard is in use. Hovering a menu item highlights it through the
// game's own browse events, a left click selects, a right click goes back and the wheel browses.
namespace menumouse {

// window thread, each message (from kbm::Message): clicks, the wheel, key presses; captured: the cursor was already
// captured (a click that captures it is not a menu click)
void Message(uint32_t msg, uintptr_t wp, intptr_t lp, bool captured);
// render thread, inside the ImGui frame, after the other overlays: the pointer
void Ui();
// any thread: the pointer is up (or was a moment ago); the keyboard's mouse bindings and the mouse-as-stick are off
bool Active();
// any thread: the front end's menus are up (not the pause screen, not play)
bool FrontEnd();

// the pointer over the PC options overlays (pc_menu.cpp, render thread): position in the ImGui display, false when
// it is hidden or outside the window
bool Pointer(float& x, float& y);
bool Moved();          // since the last call to Moved
int TakeLeftClicks();  // since the last call
int TakeRightClicks();
int TakeWheel();       // notches, up positive

// game hooks (src/game/hooks.cpp), game thread
// after IStudio's input for a frame (0x51690, ecx = the IStudio): the pointer's work on that studio's current screen
void StudioInput(X86Context& ctx, uint32_t studio);
// a sound starts (0x7F780, record = its request): true to drop it (held back while the pointer's browse steps run;
// only the last step's sounds are played)
bool SoundStart(uint32_t record);
// the studio's transform callback (0x51C10): action 1 begins a control's drawing (transform = its state + 8), 2 ends it
void Transform(uint32_t action, uint32_t transform);
// a font prints a string (0x45AC0, ecx = the font) at x, y in the guest's screen pixels
void TextPrinted(X86Context& ctx, uint32_t font, float x, float y, uint32_t text);
// after it printed: on the pause page, OPTIONS is printed after QUIT, between CONTINUE and QUIT
void TextDone(X86Context& ctx, uint32_t font, float x, float y, uint32_t text);

// the pause page's OPTIONS (docs/pc_menu.md), game thread: the keyboard's side is pc_menu.cpp's
enum PauseMove { kPauseNone, kPauseBack, kPauseForward, kPauseToContinue, kPauseResume };
int PauseIndex();     // the pause page is up: the game's index (0 CONTINUE, 1 QUIT), else -1
bool PauseOptions();  // OPTIONS is highlighted
void PauseRequest(PauseMove move);  // done at the pause studio's next input: back or forward along CONTINUE, OPTIONS,
                                    // QUIT; to CONTINUE; or resume the game (CONTINUE, selected)

// the dev build's hit-box view (src/dev/): the current screen's items in the window, render thread
void DrawHitBoxes();

// the dev build's box editor (src/dev/), any thread: the menu screen the pointer saw last
struct ScreenInfo {
    bool valid = false;  // a studio ran its menu input a moment ago
    bool pause = false;  // the pause screen's studio, else the front end's
    uint32_t controls = 0, maps = 0, objects = 0;  // the screen's signature
    uint16_t id = 0, group = 0;                    // its UIS screen id and group
    int highlighted = -1;                          // the highlighted item's control (-2 the PC box), -1 none
    // the shell's 640 x 448 space to the picture (0..1): u = left + x / 640 * sx, v = top + y / 448 * sy
    float left = 0, top = 0, sx = 1, sy = 1;
};
ScreenInfo CurrentScreen();
// the game's picture in the ImGui display (render thread)
void PictureRect(float& x, float& y, float& w, float& h);

}  // namespace menumouse
