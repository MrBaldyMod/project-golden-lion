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
float Sensitivity();  // look speed multiplier, [mouse] sensitivity
float ZoomSlowdown();  // [mouse] zoom_slowdown: 0 aiming does not slow the mouse, 1 as much as the game slows a stick
void SetSensitivity(float v);
void SetZoomSlowdown(float v);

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
