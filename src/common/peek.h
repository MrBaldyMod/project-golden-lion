#pragma once
#include <cstdint>

// Peeking over and under cover (docs/input.md "Peeking"). While aiming, the move stick's forward axis raises the
// crouched player's eye toward standing height, or lowers the standing player's toward crouching. The game moves the
// eye 42% of the way to the target each frame (at most a 15th of the stand-crouch range a frame): a jump of about
// 0.1 s at 60 FPS and quicker still above it. With peek_time (settings.toml, milliseconds, default 150) the eye eases
// there instead, the same at any frame rate; 0 is the console's behaviour.
namespace peek {

extern uint32_t g_time_ms;

}  // namespace peek
