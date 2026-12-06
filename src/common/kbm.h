#pragma once
#include <cstdint>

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

}  // namespace kbm
