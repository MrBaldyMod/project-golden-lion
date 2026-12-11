#pragma once
#include <cstdint>

struct X86Context;

// Frame rates above 60 in play (docs/frame_rate.md). The game measures time in ticks, 60ths of a second (59.94 Hz
// counted as 60). With the frame rate limit at 30 or 60, or outside play, each frame gets whole ticks as on the
// console. Above 60, or unlocked, each gameplay frame gets the real time since the last as a fractional delta, and
// the few places that truncate the delta to whole ticks get whole ticks from a remainder carried between frames.
namespace framerate {

// the frame clock (0xA96C0): whole ticks since its last call, for the game's loops
uint32_t ClockTicks();
float FaderTicks();  // the ticks the clock hands on (0x458C0): this frame's, fractional in fine frames

void GameFrame(uint8_t* base);  // the gameplay frame (0xA8230) is about to run: its delta, if fractional
void Presenting();              // a frame is presented (0xA9690): the frame-rate limit it is paced by

bool Fine();  // this frame's delta is fractional: in play with a limit above 60, or none

// whole ticks of dt with key's remainder carried from its last call (for code that truncates the delta)
uint32_t Whole(uint64_t key, float dt);
void Borrow(uint64_t key);  // takes a tick from key's remainder ahead of time (it goes below 0, Whole repays it)
enum Site : uint64_t { kLevelTimer = 1, kPause, kFuse, kTank, kLanding, kExclusion, kWeight, kLandmark, kTimeStamp, kLight };
inline uint64_t Key(Site site, uint32_t object) { return (uint64_t(site) << 32) | object; }

// a stamp of the typed mission text (0x87C30 landmark, 0x87DE0 time; cdecl (delta)): in fine frames it gets whole
// ticks, and a character waits for a tick, so it types at the console's speed. timer: the stamp's seconds since its
// last character (a function static)
void TypeStamp(X86Context& ctx, uint8_t* base, Site site, uint32_t timer, void (*original)(X86Context&, uint8_t*));

}  // namespace framerate
