#pragma once
#include <cstdint>

// Subtitles over the game's movies (intro, mission briefings, history and making-of movies, credits; docs/subtitles.md
// "Movies"). The game has no text for them: each movie's lines are in resources\subtitles\movies\<name>.srt (the
// movie file's name: intro.srt, brief11.srt), read each time the movie starts, and drawn over the picture by the time
// since it started, while movie_subtitles and subtitles are on (PC Options > General > Subtitles > Movie subtitles).
namespace moviesubs {

extern bool g_enabled;  // movie_subtitles in settings.toml

// the movie player (0xA7550) opens path (a guest string) / returns: on the game thread
void Opened(uint8_t* base, uint32_t path);
void Closed();

void Ui();  // ImGui drawing, each frame

}  // namespace moviesubs
