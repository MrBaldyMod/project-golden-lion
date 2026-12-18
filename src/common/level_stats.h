#pragma once

// The level stats display (PC Options > General > Level stats): the player's health and the share of the level's
// enemies killed, in a small box in the FPS counter's corner, to follow a level's star rating while playing.
//
// The rating (shell 0x7B880, at the level's end): kills / the level's enemy count x 100, at most 100. 95 or more with
// 75 or more health at the end gives 3 stars (gold), 95 or more alone 2, else 1. The enemy count is a fixed number
// per level, from its level resource at load; enemies that come later (alarms, reinforcements) don't raise it, and
// killing them counts. docs/level_stats.md.
namespace levelstats {

extern bool g_enabled;  // level_stats in settings.toml

void Frame();          // game thread, after each gameplay frame (0xA8230): reads health and kills
void Ui(float top);    // each frame, in the FPS counter's corner, below height top (0: at the top)
float Bottom();        // where the box ends, 0 when it is not there

}  // namespace levelstats
