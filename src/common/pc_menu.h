#pragma once
#include <cstdint>

#include "core/input.h"

struct ImFont;

// PC options: an extra box on the front end's Options screen (the blank radio above the Controller box), and OPTIONS on
// the pause page (menu_mouse.cpp draws it), that open a page of PC settings drawn over the game with ImGui. See
// docs/pc_menu.md.
namespace pcmenu {

// settings the page owns, kept in settings.toml as GameInfo options
extern bool g_tv_safe_area;  // tv_safe_area: the game's 2.5% border for TVs
extern uint32_t g_volume;    // master_volume, percent

void Init();    // after the settings load
void Window();  // the game window is up, before the renderer: fonts
void Ui();      // each frame, inside the ImGui frame
void Pad(int port, input::Pad& pad);  // after the keyboard: takes the buttons the entry and the page use
// window thread, each message: a key for a binding being changed; true when it took the message
bool Message(uint32_t msg, uintptr_t wp, intptr_t lp);
// the game set its screen's title-safe rectangle (0x9AA50, ecx = the screen): put the setting's in its place
void SafeAreaComputed(uint32_t screen);

// for the menu pointer (menu_mouse.cpp)
uint32_t ScreenObject();  // the game's screen object, 0 until it is set up
bool Overlay();           // the PC options page or the quit question is up: they take the mouse themselves
const float* BoxRect();   // the PC box on the Options screen, in the shell's 640 x 448 space (left, top, right, bottom)
bool BoxSelected();       // game thread: the PC box is highlighted
void SelectBox(bool on);  // game thread: on while the Controller box is highlighted, as Right from it does
void OpenPage();          // game thread: Enter on the PC box
void OpenPagePaused();    // game thread: OPTIONS on the pause page selected
void AskQuit();           // game thread: Back on the main menu

// render thread: the page's font (a system font, ImGui's own if none), for other overlays
ImFont* Font();

}  // namespace pcmenu
