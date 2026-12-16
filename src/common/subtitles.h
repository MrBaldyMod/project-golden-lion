#pragma once
#include <cstdint>

struct X86Context;

// English subtitles for the lines spoken in English (docs/subtitles.md). Each voice sample in the game's sound banks
// may carry a subtitle block (LUMS) in five languages; the English slot is empty for lines spoken in English, so the
// game's sound user data callback (0x7FCB0) shows nothing for them. After that callback, a block whose slot for the
// game's language is empty gets its English line from resources\subtitles.toml (keyed by a hash of the block's
// Spanish and Italian text) and is shown through the game's own DisplaySubtitle for the length of its sample, while
// Subtitles is on in the game's Options.
namespace subtitles {

// `subtitles` in settings.toml (PC Options > General > Subtitles): the game's own Subtitles option (shell +0x218 bit 0),
// kept in step with it both ways. Ours is put into the game's at each present when they differ (a load, the shell's
// setup); a change on the game's Subtitles screen is taken into ours and saved.
extern bool g_enabled;
void Present();                       // game thread, each frame (0xA9690)
void ShellMessage(uint32_t before);   // game thread, after the shell's message handler (0x50070): bit 0 before it ran

// after the game's user data callback ran on the record at args (guest address: type, data, size)
void Delivered(X86Context& ctx, uint32_t args);

// A level's setup is done (the fade call from 0xA90F5, just before the level loop) / a gameplay frame ran (0xA8230):
// the level's start lasts until 3 s after its first frame.
void LevelStarting();
void GameFrame();

// The game's popup messages are about to be drawn (0x842F0, handler = ecx): each subtitle line is centred (the game
// prints them from a fixed left margin) and the dark band behind them fitted to the lines shown (the game's runs from
// y 322 to the bottom of its 448-line screen).
void PopupsDrawing(X86Context& ctx, uint32_t handler);

// a bank sample is about to start (0xBF090: bank handle, sample index): true to refuse it, for voice lines the game
// plays at a level's start that don't belong there (the list in subtitles.cpp). Any thread.
bool MutedSample(uint32_t handle, uint32_t index);

}  // namespace subtitles
