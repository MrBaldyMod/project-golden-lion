#pragma once
#include <cstdint>

#include "core/input.h"

// keyboard and mouse as a virtual controller on port 1 (GameInfo hooks)
namespace kbm {

void Window(void* hwnd);  // registers raw mouse input
bool Message(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);  // mouse, focus, capture
void Pad(int port, input::Pad& pad);  // keys and mouse into port 1's report

}  // namespace kbm
