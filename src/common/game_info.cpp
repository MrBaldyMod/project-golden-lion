#include "app/app.h"
#include "auto_load.h"
#include "blood.h"
#include "corpses.h"
#include "decals.h"
#include "fov.h"
#include "fps_display.h"
#include "gunfire.h"
#include "level_stats.h"
#include "lighting.h"
#include "peek.h"
#include "smaa.h"
#include "widescreen.h"
#include "kbm.h"
#include "menu_mouse.h"
#include "movie_subtitles.h"
#include "subtitles.h"
#include "movies.h"
#include "pc_menu.h"
#include "quick_save.h"
#if MOHF_DEV
#include "dev/dev.h"  // local dev tools, only in the dev build (src/dev/ is git-ignored)
#endif

namespace {
// window messages: the dev tools' keys first (dev build only), then the keyboard and mouse
bool Message(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result) {
#if MOHF_DEV
    if (dev::Message(hwnd, msg, wp, lp, result)) return true;
#endif
    return kbm::Message(hwnd, msg, wp, lp, result);
}
// each port's report: the keyboard and mouse into port 1; in the dev build a dev tool may hold the keyboard
void Pad(int port, input::Pad& pad) {
#if MOHF_DEV
    if (dev::Pad(port, pad)) return;
#endif
    kbm::Pad(port, pad);
}
// ImGui drawing each frame: movie subtitles, the FPS counter and level stats, the PC options entry and page, the dev overlay (dev build only), the menu pointer, then
// the quick save message
void Ui(double fps) {
    moviesubs::Ui();
    fpsdisplay::Ui(fps);
    levelstats::Ui(fpsdisplay::End());
    pcmenu::Ui();
#if MOHF_DEV
    dev::Ui(fps);
#endif
    menumouse::Ui();
    quicksave::Ui();
}
}  // namespace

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
                {"master_volume", nullptr, &pcmenu::g_volume},
                {"fov", nullptr, &fov::g_fov},
                {"fixed_fov", &fov::g_fixed, nullptr},
                {"fixed_fov_guns_only", &fov::g_fixed_guns_only, nullptr},
                {"show_fps", &fpsdisplay::g_enabled, nullptr},
                {"fps_top_right", &fpsdisplay::g_top_right, nullptr},
                {"level_stats", &levelstats::g_enabled, nullptr},
                {"widescreen", &widescreen::g_enabled, nullptr},
                {"hud_edges", &widescreen::g_hud_edges, nullptr},
                {"max_decals", nullptr, &decals::g_max},
                {"blood", &blood::g_enabled, nullptr},
                {"blood_splats", nullptr, &blood::g_splats_kept},
                {"blood_size_min", nullptr, &blood::g_size_min},
                {"blood_size_max", nullptr, &blood::g_size_max},
                {"corpses", &corpses::g_enabled, nullptr},
                {"max_corpses", nullptr, &corpses::g_max},
                {"atmosphere", &lighting::g_atmosphere, nullptr},
                {"dynamic_lights", &lighting::g_lights, nullptr},
                {"ssao", &lighting::g_ssao, nullptr},
                {"smaa", &smaa::g_enabled, nullptr},
                {"taa", &smaa::g_taa, nullptr},
                {"taa_sharpen", nullptr, &smaa::g_sharpen},
                {"contact_shadows", &lighting::g_shadows, nullptr},
                {"volumetric_fog", &lighting::g_vfog, nullptr},
                {"skip_intros", &movies::g_skip_intros, nullptr},
                {"subtitles", &subtitles::g_enabled, nullptr},
                {"movie_subtitles", &moviesubs::g_enabled, nullptr},
                {"gunfire_tails", &gunfire::g_tails, nullptr},
                {"peek_time", nullptr, &peek::g_time_ms},
                {"auto_load", &autoload::g_enabled, nullptr}},
    .load = kbm::Load,                    // [controls] and [mouse] from the settings file's toml::table
    .save = kbm::Save,                    // writes them back into it
    .init = [] {                          // after the settings load: writes the default settings file if missing
        kbm::Init();
        pcmenu::Init();
        widescreen::Start();              // the renderer extension, before the renderer is made
    },
    .loaded = nullptr,                    // image in memory, before its entry point runs
    .window = [](void* hwnd) {            // the game window is up: raw mouse input, the PC options page's font
        kbm::Window(hwnd);
        pcmenu::Window();
    },
    .message = Message,                   // window messages first; true takes one
    .ui = Ui,                             // ImGui drawing each frame
    .pad = Pad,                           // keyboard and mouse into port 1
    .rumble = nullptr,                    // changes a rumble before it is set
};
