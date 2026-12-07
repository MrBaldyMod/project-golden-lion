#include "app/app.h"
#include "kbm.h"
#include "pc_menu.h"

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
    .options = {{"tv_safe_area", &pcmenu::g_tv_safe_area, nullptr},  // game settings kept in the settings file
                {"master_volume", nullptr, &pcmenu::g_volume}},
    .load = kbm::Load,                    // [controls] and [mouse] from the settings file's toml::table
    .save = kbm::Save,                    // writes them back into it
    .init = [] {                          // after the settings load: writes the default settings file if missing
        kbm::Init();
        pcmenu::Init();
    },
    .loaded = nullptr,                    // image in memory, before its entry point runs
    .window = [](void* hwnd) {            // the game window is up: raw mouse input, the PC options page's font
        kbm::Window(hwnd);
        pcmenu::Window();
    },
    .message = kbm::Message,              // window messages first; true takes one
    .ui = [](double) { pcmenu::Ui(); },   // ImGui drawing each frame: the PC options entry and page
    .pad = kbm::Pad,                      // keyboard and mouse into port 1
    .rumble = nullptr,                    // changes a rumble before it is set
};
