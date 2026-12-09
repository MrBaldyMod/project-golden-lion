#pragma once
#include <cstdint>

struct X86Context;

// Loading the last game at launch (docs/auto_load.md). The game keeps no profile: its progress (0x18E4 bytes at the
// progress object 0x2FA430) starts fresh at every launch until a game is loaded from the mission log. With auto_load,
// the save last used is loaded once, as the mission log's Load does, as the front end is first set up. "Last used"
// is the newer of: the save last loaded (its folder in hdd\last_save.txt, written at each load) and the save last
// written (the newest game.xsv). With no saves, or if the load fails, the game starts fresh as before.
namespace autoload {

extern bool g_enabled;  // auto_load in settings.toml (not on the PC Options page)

// in the front end's setup (0x7DAE0), before the shell studio opens its first screen (0x515C0): the first time only,
// load the last game (so the main menu's script sees it from the start)
void FrontEndReady(X86Context& ctx);

// each front end frame (studio input, 0x51690): once the sound is set up, applies the loaded game's sound options
// (0x7D250), which the load at boot could not
void Frame(X86Context& ctx);

// after the progress object's LoadGame (0x7DEE0; device, index) returned ok: remember the save's folder
void Loaded(uint32_t device, uint32_t index, bool ok);

}  // namespace autoload
