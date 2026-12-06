#include "app/app.h"
#include "kbm.h"

// what the runtime asks of the game; strings must be set, hooks may stay null
const app::GameInfo app::kGame = {
    .title = L"Medal of Honor: Frontline",               // window and splash
    .short_title = L"MOHF",               // message boxes
    .name = L"MOHF",                      // window classes, crash dumps, handover event
    .log = "mohf",                        // log file prefix
    .settings = "settings.toml",          // settings file beside the exe
    .splash = L"splash",                  // optional splash.png or splash.bmp beside the exe
    .missing = L"Put the game in the assets folder: its disc image (.iso), or DEFAULT.XBE with its folders beside it.",
    .images = {{"DEFAULT.XBE", "MOHF"}},  // each recompiled xbe and its exe, for title launches
    .options = {},                        // game settings kept in the settings file
    .load = nullptr,                      // reads more from the settings file's toml::table
    .save = nullptr,                      // writes more into it
    .init = nullptr,                      // after the settings load, before the window and boot
    .loaded = nullptr,                    // image in memory, before its entry point runs
    .window = kbm::Window,                // the game window is up: raw mouse input
    .message = kbm::Message,              // window messages first; true takes one
    .ui = nullptr,                        // ImGui drawing each frame
    .pad = kbm::Pad,                      // keyboard and mouse into port 1
    .rumble = nullptr,                    // changes a rumble before it is set
};
