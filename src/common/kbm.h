#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "core/input.h"

// keyboard and mouse as a virtual controller on port 1 (GameInfo hooks)
namespace kbm {

// settings: the [controls] and [mouse] tables of settings.toml (settings.default.toml holds the defaults)
void Load(const void* table);  // toml::table, after the defaults
void Save(void* table);        // writes the bindings and mouse settings back
void Init();                   // after the settings load: writes the default file if there is none

void Window(void* hwnd);  // registers raw mouse input
bool Message(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);  // mouse, focus, capture
void Pad(int port, input::Pad& pad);  // keys and mouse into port 1's report
// mouse counts since the last call (x right, y down), for the look hooks; while these are taken the mouse leaves the
// right stick alone
bool TakeLook(int32_t& dx, int32_t& dy);
// scope zoom steps since the last call from the zoom_in / zoom_out keys (+1 a press or wheel notch in, -1 out), for
// the on-foot look hook each frame; nothing after a pause or a menu
int TakeZoomSteps();
// the weapon category whose key went down since the last call (1 primary, 2 pistol, 3 special, 4 grenade), 0 for
// none, for the player script hook each frame (src/game/hooks.cpp); nothing after a pause or a menu
int TakeWeaponCategory();
// our own keys, which press nothing on the controller ([controls] quick_save, quick_load)
enum class Hotkey { QuickSave = 1, QuickLoad = 2 };
bool HotkeyDown(Hotkey which);  // one of its keys is down and the window has focus, any thread
float Sensitivity();  // look speed multiplier, [mouse] sensitivity
// [mouse] zoom_sensitivity: the mouse while aiming, 0 slowed as much as the game slows a stick, 1 not slowed;
// a scope also follows its zoom (mouse_look.cpp)
float ZoomSensitivity();
void SetSensitivity(float v);
void SetZoomSensitivity(float v);
// [movement] walk_speed: the movement keys' speed while the walk key is held, percent of full, 10 to 90
int WalkPercent();
void SetWalkPercent(int percent);

// the bindings, for the PC options page (pc_menu.cpp); any thread
int ActionCount();
const char* ActionName(int action);  // key in [controls]
std::vector<int> Keys(int action);
void SetKeys(int action, std::vector<int> keys);
void ResetKeys();  // the defaults of settings.default.toml
const char* KeyName(int code);  // as the settings file names it, "?" for none
// the key a window message presses, 0 for none: keys (left and right modifiers told apart), mouse buttons, the wheel
int KeyFromMessage(uint32_t msg, uintptr_t wp, intptr_t lp);
// the [controls] and [mouse] values as the settings file writes them, for a save that keeps the file's comments
std::string KeysToml(int action);  // ["W", "Up"]

}  // namespace kbm
