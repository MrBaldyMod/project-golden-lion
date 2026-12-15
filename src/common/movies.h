#pragma once
#include <cstdint>

// Movies at boot. Before the main menu the game plays data\Movies\ealogo, title and intro (each with a language
// suffix, .mpc) through its movie player (0xA7550, thiscall on 0x156268: path, flag), unless byte 0x2FBD20 is set (a
// switch nothing in the game writes). Those three names are made only there; the bonus, briefing and attract movies
// use other names. With skip_intros the player is handed a name that does not exist, so it takes its own
// "file not found" way out and the game goes on to the next movie, then the menu.
namespace movies {

extern bool g_skip_intros;  // skip_intros in settings.toml (PC Options > General > Skip intros), read at boot

// before the movie player opens path (a guest string): with skip_intros, a boot movie's name is replaced in place
void Opening(uint8_t* base, uint32_t path);

// the movie player plays a movie to its end before it returns: the game thread marks the call, so the renderer can
// keep a movie's frames 4:3 (widescreen.cpp)
void Started();
void Ended();
bool Playing();  // any thread

}  // namespace movies
