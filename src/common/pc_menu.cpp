// PC options (docs/pc_menu.md). The front end runs on EA's UI studio: the shell (CShellMenu, 0x2FA430) holds its
// studio at +0x18F4, whose info record lists the loaded screens and the current one. On the Options screen
// (Options_Main.SCR) each of the six boxes is an item control whose enable flag is set while it is highlighted. The
// blank radio above the Controller box has no control: this file adds it. Up from the Controller box highlights it,
// drawn over the game, and Enter opens the PC options page; while either is up the game gets no menu input from
// port 1. Every change applies at once and is written to settings.toml when the page closes, keeping its comments.
#include "pc_menu.h"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include <imgui.h>

#include "app/app.h"
#include "audio/audio.h"
#include "core/log.h"
#include "blood.h"
#include "corpses.h"
#include "decals.h"
#include "fov.h"
#include "fps_display.h"
#include "widescreen.h"
#include "kbm.h"
#include "lighting.h"
#include "kernel/kernel.h"
#include "menu_mouse.h"

namespace pcmenu {

bool g_tv_safe_area = false;
uint32_t g_volume = 100;

namespace {

// ---- the game's front end ----

constexpr uint32_t kShell = 0x2FA430;                 // CShellMenu
constexpr uint32_t kStudioInfo = kShell + 0x18F4;     // its IStudio: the UIS info record pointer first
constexpr uint32_t kStudioActive = kShell + 0x190C;   // byte: the studio runs (0x79540)
constexpr uint32_t kUisMagic = 0x5549535F;            // 'UIS_', UIS info +0 (0x4E6C9)
// UIS info: +0x24 current screen (-1 none), +0x2C screen count, +0x30 screens (12 bytes: +8 the screen's data)
// screen data (the SCR after loading): +0 control count, +4 controls (20 bytes: +0 control state), +8 map count,
// +0x18 object count. Control state: +4 enable.
// Options_Main.SCR: 23 controls, 14 maps, 2 objects. Items are controls 1, 3, 5, 7, 9 and 11, each with its highlight
// as the next control; the highlights' positions (control state +8, +0xC) place them: 5 is the Controller box.
constexpr uint32_t kOptionsControls = 23, kOptionsMaps = 14, kOptionsObjects = 2;
constexpr int kControllerItem = 5;
// Master_Main.SCR, the main menu: 37 controls, 31 maps, 2 objects. Control 29 is its own dialog (the Xbox's "free
// blocks" / launch the dashboard question), enabled while it is up.
constexpr uint32_t kMainControls = 37, kMainMaps = 31, kMainObjects = 2;
constexpr int kMainDialog = 29;

// the shell's screen space: 640 x 448, inside the title-safe rectangle of the game's screen object
constexpr float kShellW = 640.0f, kShellH = 448.0f;
// the blank radio's front, and the title plate's black inside (where the highlighted box's name shows), in that space
constexpr float kBox[4] = {184, 205, 282, 264};
constexpr float kPlate[4] = {85, 29, 250, 131};

// the guest's 4 GB is reserved, but only committed pages can be read; the heap and contiguous memory (0x80000000)
// are both in play
bool Committed(uint32_t va) {
    MEMORY_BASIC_INFORMATION mi;
    return VirtualQuery(kernel::g_base + va, &mi, sizeof(mi)) == sizeof(mi) && mi.State == MEM_COMMIT &&
           !(mi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
}
bool Readable(uint32_t va, uint32_t size = 4) {
    if (!kernel::g_base || va < 0x10000 || va + size < va) return false;
    return Committed(va) && ((va & ~0xFFFu) == ((va + size - 1) & ~0xFFFu) || Committed(va + size - 1));
}
uint32_t R32(uint32_t va) { return Readable(va) ? kernel::R32(va) : 0; }
// a pointer the loader may have left as an offset into its block
uint32_t Ptr(uint32_t block, uint32_t v) { return v && v < 0x10000 ? block + v : v; }

struct ShellState {
    bool options = false;  // the Options screen is the current one
    int item = -1;         // its highlighted item control, -1 for none
    bool main = false;     // the main menu is the current screen, without its own dialog up
};

bool Is(uint32_t data, uint32_t controls, uint32_t maps, uint32_t objects) {
    return Readable(data, 0x20) && kernel::R32(data) == controls && kernel::R32(data + 8) == maps &&
           kernel::R32(data + 0x18) == objects;
}

// a control's enable flag
bool Enabled(uint32_t data, int control) {
    uint32_t state = Ptr(data, R32(Ptr(data, kernel::R32(data + 4)) + uint32_t(control) * 20));
    return Readable(state, 8) && kernel::R32(state + 4) == 1;
}

// where reading the shell stopped, logged as it changes
void Why(int step, uint32_t a = 0, uint32_t b = 0) {
    static int told = -1;
    if (step == told) return;
    told = step;
    const char* what[] = {"the shell's studio is not running", "the studio info is not readable",
                          "the studio info has no UIS magic", "no current screen", "reading the current screen"};
    LOGR("pc menu: %s (%08X %08X)", what[step], a, b);
}

ShellState ReadShell() {
    ShellState s;
    if (!kernel::g_base) return s;
    if (!kernel::G<uint8_t>(kStudioActive)) return Why(0), s;
    uint32_t info = R32(kStudioInfo);
    if (!Readable(info, 0x60)) return Why(1, info), s;
    if (kernel::R32(info) != kUisMagic) return Why(2, info, kernel::R32(info)), s;
    uint32_t current = kernel::R32(info + 0x24), count = kernel::R32(info + 0x2C);
    if (current >= count || count > 256) return Why(3, current, count), s;
    Why(4, current, count);
    uint32_t screen = kernel::R32(info + 0x30) + current * 12;
    uint32_t data = R32(screen + 8);
    static uint32_t told_screen = ~0u, told_data = ~0u;
    bool match = Is(data, kOptionsControls, kOptionsMaps, kOptionsObjects);
    bool main = Is(data, kMainControls, kMainMaps, kMainObjects);
    if (current != told_screen || data != told_data) {
        told_screen = current;
        told_data = data;
        LOGR("pc menu: shell screen %u of %u, data %08X (%u controls)%s", current, count, data,
             Readable(data) ? kernel::R32(data) : 0, match ? ", the Options screen" : main ? ", the main menu" : "");
    }
    if (main) s.main = !Enabled(data, kMainDialog);
    if (!match) return s;
    s.options = true;
    for (int i = 1; i <= 11; i += 2) {
        if (Enabled(data, i)) {
            s.item = i;
            break;
        }
    }
    static int told_item = -2;
    if (s.item != told_item) {
        told_item = s.item;
        LOGR("pc menu: Options item %d highlighted", s.item);
    }
    return s;
}

// the game's screen object, from 0x9AA50: +0x58 width, +0x5C height, +0x8C..+0x98 the safe rectangle (left, top,
// right, bottom), +0x9C/+0xA0 its size over the screen's, +0xA4/+0xA8 its left and top as floats
std::atomic<uint32_t> g_screen{0};

void WriteSafeArea(uint32_t screen) {
    if (!screen || !Readable(screen + 0x58, 0x54)) return;
    int32_t w = int32_t(kernel::R32(screen + 0x58)), h = int32_t(kernel::R32(screen + 0x5C));
    if (w <= 0 || h <= 0) return;
    // the game's margins: 2.5% of each side, 1.8% in its mode 3 (screen +0x50 == 3 and +0x54 == 0)
    float k = !g_tv_safe_area ? 0.0f
              : (kernel::R32(screen + 0x54) == 0 && kernel::R32(screen + 0x50) == 3) ? 0.018f
                                                                                       : 0.025f;
    int32_t left = int32_t(std::lrint(w * k)), top = int32_t(std::lrint(h * k));
    int32_t right = int32_t(std::lrint(w - w * k)), bottom = int32_t(std::lrint(h - h * k));
    float sx = float(right - left) / float(w), sy = float(bottom - top) / float(h);
    auto wf = [](uint32_t va, float v) {
        uint32_t u;
        std::memcpy(&u, &v, 4);
        kernel::W32(va, u);
    };
    kernel::W32(screen + 0x8C, uint32_t(left));
    kernel::W32(screen + 0x90, uint32_t(top));
    kernel::W32(screen + 0x94, uint32_t(right));
    kernel::W32(screen + 0x98, uint32_t(bottom));
    wf(screen + 0x9C, sx);
    wf(screen + 0xA0, sy);
    wf(screen + 0xA4, float(left));
    wf(screen + 0xA8, float(top));
}

// ---- settings.toml, written in place ----

struct Value {
    const char* table;  // "" for the top level
    const char* key;
    std::string text;   // as TOML
};

// the value's end on a line "key = value  # comment": before the comment, outside strings
size_t ValueEnd(const std::string& line, size_t from) {
    bool quoted = false;
    int depth = 0;
    for (size_t i = from; i < line.size(); i++) {
        char c = line[i];
        if (c == '"' && (i == 0 || line[i - 1] != '\\')) quoted = !quoted;
        else if (!quoted && c == '[') depth++;
        else if (!quoted && c == ']') depth--;
        else if (!quoted && depth <= 0 && c == '#') {
            size_t end = i;
            while (end > from && (line[end - 1] == ' ' || line[end - 1] == '\t')) end--;
            return end;
        }
    }
    size_t end = line.size();
    while (end > from && (line[end - 1] == ' ' || line[end - 1] == '\t' || line[end - 1] == '\r')) end--;
    return end;
}

std::string Trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

// each value replaces its key's on that table's line, keeping the line's comment and padding; a key the file lacks
// is added after its table's last key
void SaveSettings(const std::vector<Value>& values) {
    std::filesystem::path file = app::ExeDir() / app::kGame.settings;
    std::vector<std::string> lines;
    {
        std::ifstream in(file, std::ios::binary);
        for (std::string line; std::getline(in, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
        }
    }
    for (const Value& v : values) {
        std::string table;
        int last_in_table = -1, table_start = -1;
        bool done = false;
        for (int i = 0; i < int(lines.size()) && !done; i++) {
            std::string t = Trim(lines[i]);
            if (!t.empty() && t[0] == '[') {
                table = t.substr(1, t.find(']') - 1);
                if (table == v.table) table_start = last_in_table = i;
                continue;
            }
            if (table != v.table) continue;
            if (!t.empty() && t[0] != '#') last_in_table = i;
            size_t key_at = lines[i].find_first_not_of(" \t");
            if (key_at == std::string::npos || lines[i].compare(key_at, std::strlen(v.key), v.key) != 0) continue;
            size_t eq = lines[i].find_first_not_of(" \t", key_at + std::strlen(v.key));
            if (eq == std::string::npos || lines[i][eq] != '=') continue;
            size_t from = lines[i].find_first_not_of(" \t", eq + 1);
            if (from == std::string::npos) from = lines[i].size();
            size_t end = ValueEnd(lines[i], from);
            std::string old = lines[i].substr(from, end - from);
            std::string rest = lines[i].substr(end);
            // keep a trailing comment where it was when the value's length changes
            if (!Trim(rest).empty() && rest.size() > 1) {
                size_t pad = rest.find_first_not_of(" \t");
                int spaces = int(pad) + int(old.size()) - int(v.text.size());
                rest = std::string(std::max(spaces, 1), ' ') + rest.substr(pad);
            }
            lines[i] = lines[i].substr(0, from) + v.text + rest;
            done = true;
        }
        if (done) continue;
        std::string line = std::string(v.key) + " = " + v.text;
        if (*v.table == 0) {
            int at = 0;
            while (at < int(lines.size()) && Trim(lines[at]).rfind('[', 0) != 0) at++;
            // after the last key, not under the comments that open the first table
            while (at > 0 && (Trim(lines[at - 1]).empty() || Trim(lines[at - 1])[0] == '#')) at--;
            lines.insert(lines.begin() + at, line);
        } else if (table_start >= 0) {
            lines.insert(lines.begin() + last_in_table + 1, line);
        } else {
            lines.push_back("");
            lines.push_back("[" + std::string(v.table) + "]");
            lines.push_back(line);
        }
    }
    std::filesystem::path tmp = file;
    tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary);
        for (const std::string& l : lines) out << l << "\r\n";
        if (!out) {
            LOGW("pc menu: could not write %s", tmp.string().c_str());
            return;
        }
    }
    if (!MoveFileExW(tmp.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        LOGW("pc menu: could not replace %s (%lu)", file.string().c_str(), GetLastError());
}

std::string Num(double v, int decimals) {
    char b[32];
    std::snprintf(b, sizeof(b), "%.*f", decimals, v);
    return b;
}

void SaveAll() {
    const app::Settings& s = app::Get();
    const char* modes[] = {"\"fullscreen\"", "\"borderless\"", "\"windowed\""};
    std::vector<Value> values = {
        {"", "display_mode", modes[uint32_t(s.display_mode) % 3]},
        {"", "render_percent", std::to_string(s.render_percent)},
        {"", "gamma", Num(s.gamma, 2)},
        {"", "fps_cap", std::to_string(s.fps_cap)},
        {"", "vsync", s.vsync ? "true" : "false"},
        {"", "show_fps", fpsdisplay::g_enabled ? "true" : "false"},
        {"", "fps_top_right", fpsdisplay::g_top_right ? "true" : "false"},
        {"", "tv_safe_area", g_tv_safe_area ? "true" : "false"},
        {"", "fov", std::to_string(fov::Degrees())},
        {"", "fixed_fov", fov::g_fixed ? "true" : "false"},
        {"", "fixed_fov_guns_only", fov::g_fixed_guns_only ? "true" : "false"},
        {"", "widescreen", widescreen::g_enabled ? "true" : "false"},
        {"", "hud_edges", widescreen::g_hud_edges ? "true" : "false"},
        {"", "max_decals", std::to_string(decals::g_max)},
        {"", "blood", blood::g_enabled ? "true" : "false"},
        {"", "blood_splats", std::to_string(blood::g_splats_kept)},
        {"", "corpses", corpses::g_enabled ? "true" : "false"},
        {"", "atmosphere", lighting::g_atmosphere ? "true" : "false"},
        {"", "dynamic_lights", lighting::g_lights ? "true" : "false"},
        {"", "ssao", lighting::g_ssao ? "true" : "false"},
        {"", "contact_shadows", lighting::g_shadows ? "true" : "false"},
        {"", "audio_output", std::to_string(s.audio_output)},
        {"", "master_volume", std::to_string(g_volume)},
        {"mouse", "sensitivity", Num(kbm::Sensitivity(), 2)},
        {"mouse", "zoom_sensitivity", Num(kbm::ZoomSensitivity(), 2)},
        {"movement", "walk_speed", std::to_string(kbm::WalkPercent())},
    };
    for (int i = 0; i < kbm::ActionCount(); i++) values.push_back({"controls", kbm::ActionName(i), kbm::KeysToml(i)});
    SaveSettings(values);
    LOGI("pc menu: settings saved");
}

// ---- the page ----

struct Row {
    std::string label;
    std::string help;
    std::function<std::string()> value;      // shown on the right
    std::function<float()> fill;             // a slider's position, 0..1; null for none
    std::function<void(int)> change;         // left (-1) or right (+1); null for none
    std::function<void()> activate;          // Enter; null: Enter acts as right
    float indent = 0;                        // the label's indent in shell units: a row that belongs to the one above
};

const char* kTabs[] = {"Display", "Sound", "Controls", "Keybinds"};
constexpr int kTabCount = 4;

std::atomic<bool> g_quit{false};  // the quit question is up (Backspace on the main menu)
bool g_quit_yes = false;           // its choice; No first

std::recursive_mutex g_lock;  // the page's state: the game's thread (input) and the renderer's (drawing)
std::atomic<bool> g_on_options{false};
std::atomic<bool> g_selected{false};  // the PC box is highlighted
std::atomic<bool> g_open{false};      // the page is up
int g_tab = 0;
int g_row = -1;      // -1: the tab bar
int g_scroll = 0;    // first row shown
std::atomic<int> g_capture{-1};      // the action whose key is being changed, -1 none
std::atomic<int> g_captured_key{0};  // from Message: a key code, -1 cancelled
bool g_changed = false;

// what the controller layout calls the actions
std::string ActionLabel(const char* name) {
    static const std::pair<const char*, const char*> kNames[] = {
        {"action", "Use"}, {"call_hq", "Call HQ (hints)"},   {"pause", "Pause"},
        {"dpad_up", "D-pad up"},         {"dpad_down", "D-pad down"},      {"dpad_left", "D-pad left"},
        {"dpad_right", "D-pad right"},   {"menu_accept", "Menu: select"},  {"menu_back", "Menu: go back"},
        {"next_weapon", "Next weapon"},  {"prev_weapon", "Previous weapon"}, {"aim", "Aim / zoom"},
        {"zoom_in", "Scope zoom in"},    {"zoom_out", "Scope zoom out"},  {"walk", "Walk (hold)"},
        {"weapon_primary", "Primary weapon"}, {"weapon_pistol", "Pistol"},
        {"weapon_special", "Special weapon"}, {"weapon_grenade", "Grenade"},
    };
    for (const auto& [n, label] : kNames)
        if (!std::strcmp(n, name)) return label;
    std::string s = name;
    std::replace(s.begin(), s.end(), '_', ' ');
    if (!s.empty()) s[0] = char(std::toupper(s[0]));
    return s;
}

template <typename T>
int Cycle(T& v, const std::vector<T>& choices, int dir) {
    auto it = std::find(choices.begin(), choices.end(), v);
    int i = it == choices.end() ? (dir > 0 ? -1 : int(choices.size())) : int(it - choices.begin());
    i = std::clamp(i + dir, 0, int(choices.size()) - 1);
    v = choices[size_t(i)];
    return i;
}

std::vector<Row> Rows(int tab) {
    std::vector<Row> rows;
    app::Settings& s = app::Get();
    switch (tab) {
        case 0:
            rows.push_back({"Display mode", "Fullscreen, a borderless window over the desktop, or a window.",
                            [&s] {
                                const char* n[] = {"Fullscreen", "Borderless", "Windowed"};
                                return std::string(n[uint32_t(s.display_mode) % 3]);
                            },
                            nullptr,
                            [&s](int dir) {
                                int m = std::clamp(int(s.display_mode) + dir, 0, 2);
                                if (m == int(s.display_mode)) return;
                                s.display_mode = app::DisplayMode(m);
                                app::ApplyDisplay();
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Render resolution",
                            "The 3D picture's resolution, as a share of the screen's height. 100% matches the "
                            "screen; above it renders larger and shrinks to fit (sharper, slower), below it renders "
                            "smaller (faster, softer).",
                            [&s] {
                                // RenderScale is the guest height's multiplier: 480 lines times it are those drawn
                                int lines = int(app::RenderScale(480) * 480.0f + 0.5f);
                                return std::to_string(s.render_percent) + "% (" + std::to_string(lines) + "p)";
                            },
                            nullptr,
                            [&s](int dir) {
                                uint32_t v = s.render_percent;
                                Cycle(v, std::vector<uint32_t>{50, 75, 100, 125, 150, 200}, dir);
                                if (v == s.render_percent) return;
                                // the renderer reads it after each present and remakes its targets on a change
                                std::atomic_ref<uint32_t>(s.render_percent).store(v);
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Gamma",
                            "Brightens the dark and middle tones, for dark levels, and keeps black and white as "
                            "they are. 1.00 is the game's own picture; higher is brighter.",
                            [&s] { return Num(s.gamma, 2) + (std::fabs(s.gamma - 1.0f) < 1e-3f ? " (default)" : ""); },
                            [&s] { return (s.gamma - app::kGammaMin) / (app::kGammaMax - app::kGammaMin); },
                            [&s](int dir) {
                                float v = std::round(s.gamma * 20.0f + dir) / 20.0f;  // steps of 0.05
                                v = std::clamp(v, app::kGammaMin, app::kGammaMax);
                                if (v == s.gamma) return;
                                // the renderer compares it at each present and remakes its lookup on a change
                                std::atomic_ref<float>(s.gamma).store(v);
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Vertical sync", "Waits for the monitor's refresh: no tearing.",
                            [&s] { return std::string(s.vsync ? "On" : "Off"); }, nullptr,
                            [&s](int) {
                                s.vsync = !s.vsync;
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Frame rate limit",
                            "The most frames a second in play. The console ran at 60. Menus stay at 60, or 30. "
                            "With vertical sync on, the monitor's refresh rate is the most.",
                            [&s] {
                                if (s.fps_cap == 0) return std::string("Unlocked");
                                if (s.fps_cap == app::kFpsCapRefresh) return std::string("Monitor refresh");
                                return std::to_string(s.fps_cap) + " FPS";
                            },
                            nullptr,
                            [&s](int dir) {
                                uint32_t v = s.fps_cap;
                                Cycle(v, std::vector<uint32_t>{30, 60, 90, 120, 144, 165, 240, 0}, dir);
                                if (v != s.fps_cap) {
                                    s.fps_cap = v;
                                    g_changed = true;
                                }
                            },
                            nullptr});
            rows.push_back({"FPS counter",
                            "Shows the frames a second and the time each frame takes, in a corner of the screen.",
                            [] { return std::string(fpsdisplay::g_enabled ? "On" : "Off"); }, nullptr,
                            [](int) {
                                std::atomic_ref<bool>(fpsdisplay::g_enabled).store(!fpsdisplay::g_enabled);
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Metrics location", "The corner the FPS counter shows in.",
                            [] { return std::string(fpsdisplay::g_top_right ? "Top right" : "Top left"); }, nullptr,
                            [](int) {
                                std::atomic_ref<bool>(fpsdisplay::g_top_right).store(!fpsdisplay::g_top_right);
                                g_changed = true;
                            },
                            nullptr, 14});
            rows.push_back({"TV safe area",
                            "On, menus and the HUD keep the console's 2.5% border for TVs. Off, they fill the "
                            "screen.",
                            [] { return std::string(g_tv_safe_area ? "On" : "Off"); }, nullptr,
                            [](int) {
                                g_tv_safe_area = !g_tv_safe_area;
                                WriteSafeArea(g_screen);
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Field of view",
                            "How wide the view is in play, in horizontal degrees. 70 is the game's own. Aiming and "
                            "scopes zoom in from it; a scope at full zoom is unchanged.",
                            [] { return std::to_string(fov::Degrees()) + (fov::Degrees() == fov::kDefault ? " (default)" : ""); },
                            nullptr,
                            [](int dir) {
                                int v = std::clamp(int(fov::Degrees()) + dir * 5, int(fov::kMin), int(fov::kMax));
                                if (uint32_t(v) == fov::g_fov) return;
                                fov::g_fov = uint32_t(v);
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Fixed FOV in scenes",
                            "On: cutscenes and mounted guns show the game's own 70, then your field of view comes "
                            "back. Off: your field of view everywhere.",
                            [] { return std::string(fov::g_fixed ? "On" : "Off"); }, nullptr,
                            [](int) {
                                std::atomic_ref<bool>(fov::g_fixed).store(!fov::g_fixed);
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Mounted guns only",
                            "Yes: only mounted guns show 70; cutscenes keep your field of view. Does nothing while "
                            "Fixed FOV in scenes is Off.",
                            [] { return std::string(fov::g_fixed_guns_only ? "Yes" : "No"); }, nullptr,
                            [](int) {
                                std::atomic_ref<bool>(fov::g_fixed_guns_only).store(!fov::g_fixed_guns_only);
                                g_changed = true;
                            },
                            nullptr, 14});
            rows.push_back({"Widescreen",
                            "16:9 shows more to the sides in play, with the same height and nothing stretched; the "
                            "HUD and menus keep their shape in the middle. 4:3 is the console's picture with bars "
                            "at the sides. Needs a monitor or window 3:2 or wider.",
                            [] { return std::string(widescreen::g_enabled ? "16:9" : "4:3"); }, nullptr,
                            [](int) {
                                std::atomic_ref<bool>(widescreen::g_enabled).store(!widescreen::g_enabled);
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"HUD position",
                            "With 16:9: Edges puts the compass and the ammo at the sides of the screen, Centre keeps "
                            "the whole HUD in the middle, as on a 4:3 screen.",
                            [] { return std::string(widescreen::g_hud_edges ? "Edges" : "Centre"); }, nullptr,
                            [](int) {
                                std::atomic_ref<bool>(widescreen::g_hud_edges).store(!widescreen::g_hud_edges);
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Bullet holes",
                            "Bullet holes kept before the oldest go. 512 is the game's own. A change takes effect at "
                            "the next level start or load.",
                            [] {
                                return std::to_string(decals::g_max) +
                                       (decals::g_max == decals::kDefaultMax ? " (default)" : "");
                            },
                            nullptr,
                            [](int dir) {
                                uint32_t v = decals::g_max;
                                Cycle(v, std::vector<uint32_t>{512, 1024, 2048, 4096}, dir);
                                if (v == decals::g_max) return;
                                decals::g_max = v;
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Blood",
                            "Blood splats on walls and the ground near soldiers hit by bullets. Off, none are made "
                            "and those already there go.",
                            [] { return std::string(blood::g_enabled ? "On" : "Off"); }, nullptr,
                            [](int) {
                                std::atomic_ref<bool>(blood::g_enabled).store(!blood::g_enabled);
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Blood splats",
                            "Blood splats kept before the oldest go. A change takes effect at the next level start "
                            "or load.",
                            [] {
                                return std::to_string(blood::g_splats_kept) +
                                       (blood::g_splats_kept == blood::kSplatsDefault ? " (default)" : "");
                            },
                            nullptr,
                            [](int dir) {
                                uint32_t v = blood::g_splats_kept;
                                Cycle(v, std::vector<uint32_t>{128, 256, 512}, dir);
                                if (v == blood::g_splats_kept) return;
                                blood::g_splats_kept = v;
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Bodies",
                            "Stay: soldiers killed, friend or foe, stay where they fell, with their guns; the oldest "
                            "fade out past the limit (max_corpses in settings.toml). Fade: bodies fade away after a "
                            "few seconds, as on the console.",
                            [] { return std::string(corpses::g_enabled ? "Stay" : "Fade"); }, nullptr,
                            [](int) {
                                std::atomic_ref<bool>(corpses::g_enabled).store(!corpses::g_enabled);
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Atmosphere",
                            "God rays from the sun and distance fog, tuned for each level (resources\\lighting.toml). "
                            "Levels with none set look as before.",
                            [] { return std::string(lighting::g_atmosphere ? "On" : "Off"); }, nullptr,
                            [](int) {
                                std::atomic_ref<bool>(lighting::g_atmosphere).store(!lighting::g_atmosphere);
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Dynamic lights",
                            "Explosions, muzzle flashes and fires light the walls and floors around them. Strength "
                            "per level in resources\\lighting.toml.",
                            [] { return std::string(lighting::g_lights ? "On" : "Off"); }, nullptr,
                            [](int) {
                                std::atomic_ref<bool>(lighting::g_lights).store(!lighting::g_lights);
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Shadows",
                            "Things on screen block the dynamic lights: a crate or a soldier between a flash and the "
                            "wall behind it leaves a shadow (contact shadows, from the depth of the scene).",
                            [] { return std::string(lighting::g_shadows ? "On" : "Off"); }, nullptr,
                            [](int) {
                                std::atomic_ref<bool>(lighting::g_shadows).store(!lighting::g_shadows);
                                g_changed = true;
                            },
                            nullptr, 14});
            rows.push_back({"Ambient occlusion",
                            "Shade in corners, creases and on the ground under things, from the depth of the scene "
                            "(SSAO). Strength per level in resources\\lighting.toml.",
                            [] { return std::string(lighting::g_ssao ? "On" : "Off"); }, nullptr,
                            [](int) {
                                std::atomic_ref<bool>(lighting::g_ssao).store(!lighting::g_ssao);
                                g_changed = true;
                            },
                            nullptr});
            break;
        case 1:
            rows.push_back({"Master volume", "Everything the game plays: music, effects and speech.",
                            [] { return std::to_string(g_volume) + "%"; }, [] { return g_volume / 100.0f; },
                            [](int dir) {
                                int v = std::clamp(int(g_volume) + dir * 5, 0, 100);
                                if (uint32_t(v) == g_volume) return;
                                g_volume = uint32_t(v);
                                audio::SetVolume(g_volume / 100.0f);
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Speakers", "Automatic follows the default sound device.",
                            [&s] {
                                const char* n[] = {"Automatic", "Stereo", "5.1 surround", "Mono"};
                                return std::string(n[std::min(s.audio_output, 3u)]);
                            },
                            nullptr,
                            [&s](int dir) {
                                uint32_t v = uint32_t(std::clamp(int(s.audio_output) + dir, 0, 3));
                                if (v == s.audio_output) return;
                                s.audio_output = v;
                                audio::SetOutputMode(v);
                                g_changed = true;
                            },
                            nullptr});
            break;
        case 2:
            rows.push_back({"Mouse sensitivity", "Look speed. The game's own Invert Y option applies.",
                            [] { return Num(kbm::Sensitivity(), 2); },
                            [] { return std::clamp((kbm::Sensitivity() - 0.1f) / 4.9f, 0.0f, 1.0f); },
                            [](int dir) {
                                float v = std::round(kbm::Sensitivity() * 20.0f + dir) / 20.0f;  // steps of 0.05
                                kbm::SetSensitivity(std::clamp(v, 0.1f, 5.0f));
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Zoom sensitivity",
                            "Mouse speed while aiming. 0% slows it as much as the game slows a controller; 100% "
                            "not at all. Scopes keep the same feel at every zoom level.",
                            [] { return std::to_string(int(std::lround(kbm::ZoomSensitivity() * 100))) + "%"; },
                            [] { return kbm::ZoomSensitivity(); },
                            [](int dir) {
                                float v = std::round(kbm::ZoomSensitivity() * 10.0f + dir) / 10.0f;
                                kbm::SetZoomSensitivity(v);
                                g_changed = true;
                            },
                            nullptr});
            rows.push_back({"Walk speed",
                            "Movement speed while the Walk key is held, as a controller's stick pushed part of the "
                            "way. Any direction.",
                            [] { return std::to_string(kbm::WalkPercent()) + "%"; },
                            [] { return (kbm::WalkPercent() - 10) / 80.0f; },
                            [](int dir) {
                                kbm::SetWalkPercent((kbm::WalkPercent() / 5 + dir) * 5);  // steps of 5%
                                g_changed = true;
                            },
                            nullptr});
            break;
        case 3:
            for (int i = 0; i < kbm::ActionCount(); i++) {
                rows.push_back({ActionLabel(kbm::ActionName(i)),
                                "Enter, then press a key or mouse button for it. Escape keeps the old one.",
                                [i] {
                                    if (g_capture == i) return std::string("Press a key...");
                                    std::string out;
                                    for (int k : kbm::Keys(i)) out += (out.empty() ? "" : "  /  ") + std::string(kbm::KeyName(k));
                                    return out.empty() ? std::string("(none)") : out;
                                },
                                nullptr, nullptr,
                                [i] {
                                    g_captured_key = 0;
                                    g_capture = i;
                                }});
            }
            rows.push_back({"Reset all keys", "Back to the default keys.", [] { return std::string(); }, nullptr,
                            nullptr,
                            [] {
                                kbm::ResetKeys();
                                g_changed = true;
                            }});
            break;
    }
    return rows;
}

// rows that fit between the tabs and the note at the bottom; the drawing sets it, the input keeps the focus in it
int g_visible_rows = 6;

void Close() {
    g_open = false;
    g_capture = -1;
    if (g_changed) {
        g_changed = false;
        SaveAll();
    }
}

// ---- input ----

enum Button : uint32_t { kUp = 1, kDown = 2, kLeft = 4, kRight = 8, kAccept = 16, kBack = 32, kStart = 64 };

uint32_t Buttons(const input::Pad& pad) {
    uint32_t m = 0;
    if (pad.buttons & 1) m |= kUp;
    if (pad.buttons & 2) m |= kDown;
    if (pad.buttons & 4) m |= kLeft;
    if (pad.buttons & 8) m |= kRight;
    if (pad.buttons & 0x10) m |= kStart;
    if (pad.analog[0] > 0x40) m |= kAccept;
    if (pad.analog[1] > 0x40) m |= kBack;
    if (pad.ly > 20000) m |= kUp;
    if (pad.ly < -20000) m |= kDown;
    if (pad.lx < -20000) m |= kLeft;
    if (pad.lx > 20000) m |= kRight;
    return m;
}

// the page also takes the arrows, Enter, Escape and Backspace themselves, whatever they are bound to
uint32_t Keys() {
    HWND hwnd = static_cast<HWND>(app::Window());
    if (!hwnd || GetForegroundWindow() != hwnd) return 0;
    auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    uint32_t m = 0;
    if (down(VK_UP)) m |= kUp;
    if (down(VK_DOWN)) m |= kDown;
    if (down(VK_LEFT)) m |= kLeft;
    if (down(VK_RIGHT)) m |= kRight;
    if (down(VK_RETURN)) m |= kAccept;
    if (down(VK_BACK)) m |= kBack;
    if (down(VK_ESCAPE)) m |= kStart;
    return m;
}

void Clear(input::Pad& pad) {
    bool connected = pad.connected;
    pad = {};
    pad.connected = connected;
}

using Clock = std::chrono::steady_clock;

uint32_t g_last = 0;              // buttons held at the last call
Clock::time_point g_repeat[4];    // when each held direction repeats next

// pressed this call, with held directions repeating
uint32_t Pressed(uint32_t held) {
    auto now = Clock::now();
    uint32_t pressed = held & ~g_last;
    for (int i = 0; i < 4; i++) {
        uint32_t bit = 1u << i;
        if (pressed & bit) {
            g_repeat[i] = now + std::chrono::milliseconds(380);
        } else if ((held & bit) && now >= g_repeat[i]) {
            pressed |= bit;
            g_repeat[i] = now + std::chrono::milliseconds(70);
        }
    }
    g_last = held;
    return pressed;
}

// whatever is held now is no press, nor repeats, until let go
void Swallow() {
    g_last = ~0u;
    for (auto& t : g_repeat) t = Clock::now() + std::chrono::hours(1);
}

void PageInput(uint32_t pressed) {
    std::vector<Row> rows = Rows(g_tab);
    int n = int(rows.size());
    if (pressed & (kBack | kStart)) {
        Close();
        return;
    }
    if (g_row < 0) {
        if (pressed & kLeft) g_tab = (g_tab + kTabCount - 1) % kTabCount, g_scroll = 0;
        if (pressed & kRight) g_tab = (g_tab + 1) % kTabCount, g_scroll = 0;
        if (pressed & (kDown | kAccept)) g_row = 0;
        return;
    }
    if (pressed & kUp) g_row--;
    if (pressed & kDown) g_row = std::min(g_row + 1, n - 1);
    if (g_row < 0) return;
    g_row = std::min(g_row, n - 1);
    Row& r = rows[size_t(g_row)];
    if ((pressed & kLeft) && r.change) r.change(-1);
    if ((pressed & kRight) && r.change) r.change(+1);
    if (pressed & kAccept) {
        if (r.activate) r.activate();
        else if (r.change) r.change(+1);
    }
    g_scroll = std::clamp(g_scroll, g_row - g_visible_rows + 1, g_row);
}

// ---- the mouse ----

// what the page and the quit question drew where, for the pointer (render thread, under g_lock)
enum HitKind { kHitTab, kHitRow, kHitLess, kHitMore, kHitBar, kHitSelect, kHitBack, kHitScrollUp, kHitScrollDown,
               kHitYes, kHitNo };
struct Hit {
    ImVec2 a, b;
    HitKind kind;
    int index = 0;
    bool Contains(float x, float y) const { return x >= a.x && x < b.x && y >= a.y && y < b.y; }
};
std::vector<Hit> g_hits;

const Hit* HitAt(float x, float y) {
    const Hit* found = nullptr;
    for (const Hit& h : g_hits)  // the last drawn wins: arrows and bars lie on their row
        if (h.Contains(x, y)) found = &h;
    return found;
}

// ---- drawing ----

ImFont* g_font = nullptr;  // the page's, large; drawn at any size

struct Frame {
    float x, y, w, h;  // the game's picture in the window
};

Frame GameFrame() {
    ImVec2 d = ImGui::GetIO().DisplaySize;
    widescreen::Rect r = widescreen::Picture(d.x, d.y);  // the 4:3 picture the menus are drawn in, as shown
    return {r.x, r.y, r.w, r.h};
}

// a point in the shell's 640 x 448 space, in the window: through the game's safe rectangle when it has one
ImVec2 ShellPoint(const Frame& f, float x, float y) {
    float left = 0, top = 0, sx = 1, sy = 1;
    if (uint32_t s = g_screen; s && Readable(s + 0x58, 0x54)) {
        float w = float(kernel::R32(s + 0x58)), h = float(kernel::R32(s + 0x5C));
        if (w > 0 && h > 0) {
            left = float(int32_t(kernel::R32(s + 0x8C))) / w;
            top = float(int32_t(kernel::R32(s + 0x90))) / h;
            sx = float(int32_t(kernel::R32(s + 0x94)) - int32_t(kernel::R32(s + 0x8C))) / w;
            sy = float(int32_t(kernel::R32(s + 0x98)) - int32_t(kernel::R32(s + 0x90))) / h;
        }
    }
    return {f.x + (left + x / kShellW * sx) * f.w, f.y + (top + y / kShellH * sy) * f.h};
}

ImU32 Rgba(int r, int g, int b, int a = 255) { return IM_COL32(r, g, b, a); }
const ImU32 kGold = Rgba(206, 170, 96), kGoldDim = Rgba(120, 98, 56), kWhite = Rgba(244, 240, 228),
            kGrey = Rgba(150, 146, 136), kInk = Rgba(40, 32, 22);

ImVec2 TextSize(float size, const char* text) {
    ImFont* font = g_font ? g_font : ImGui::GetFont();
    return font->CalcTextSizeA(size, FLT_MAX, 0, text);
}

void Text(ImDrawList* dl, float size, ImVec2 at, ImU32 color, const char* text) {
    dl->AddText(g_font ? g_font : ImGui::GetFont(), size, at, color, text);
}

// text centred on a point
void TextC(ImDrawList* dl, float size, ImVec2 c, ImU32 color, const char* text) {
    ImVec2 s = TextSize(size, text);
    Text(dl, size, {c.x - s.x / 2, c.y - s.y / 2}, color, text);
}

void Arrow(ImDrawList* dl, ImVec2 c, float r, int dir, ImU32 color) {  // dir: -1 left, 1 right, -2 up, 2 down
    if (dir == -1) dl->AddTriangleFilled({c.x - r, c.y}, {c.x + r * 0.7f, c.y - r}, {c.x + r * 0.7f, c.y + r}, color);
    if (dir == 1) dl->AddTriangleFilled({c.x + r, c.y}, {c.x - r * 0.7f, c.y + r}, {c.x - r * 0.7f, c.y - r}, color);
    if (dir == -2) dl->AddTriangleFilled({c.x, c.y - r}, {c.x + r, c.y + r * 0.7f}, {c.x - r, c.y + r * 0.7f}, color);
    if (dir == 2) dl->AddTriangleFilled({c.x, c.y + r}, {c.x - r, c.y - r * 0.7f}, {c.x + r, c.y - r * 0.7f}, color);
}

// the entry on the Options screen: a label on the blank radio, lit while highlighted, and the box's name on the
// title plate in place of the Controller's
void DrawEntry(ImDrawList* dl, const Frame& f, bool selected) {
    ImVec2 a = ShellPoint(f, kBox[0], kBox[1]), b = ShellPoint(f, kBox[2], kBox[3]);
    float unit = f.h / kShellH;
    if (selected) {
        float pulse = 0.75f + 0.25f * std::sin(float(ImGui::GetTime()) * 4.0f);
        dl->AddRectFilled(a, b, Rgba(255, 236, 190, int(46 * pulse)), 3 * unit);
        for (int i = 0; i < 3; i++) {
            float g = (3 - i) * 1.6f * unit;
            dl->AddRect({a.x - g, a.y - g}, {b.x + g, b.y + g}, Rgba(230, 196, 110, int((70 + 60 * i) * pulse)),
                        4 * unit, 0, 1.2f * unit);
        }
    }
    // a paper label like the radios' own
    ImVec2 c{(a.x + b.x) / 2, (a.y + b.y) / 2};
    float size = 11.0f * unit;
    const char* label = "PC OPTIONS";
    ImVec2 ts = TextSize(size, label);
    ImVec2 la{c.x - ts.x / 2 - 4 * unit, c.y - ts.y / 2 - 2 * unit}, lb{c.x + ts.x / 2 + 4 * unit, c.y + ts.y / 2 + 2 * unit};
    dl->AddRectFilled(la, lb, selected ? Rgba(246, 238, 214) : Rgba(196, 188, 166, 235), 1.5f * unit);
    dl->AddRect(la, lb, Rgba(90, 80, 60, 200), 1.5f * unit, 0, 1.0f);
    TextC(dl, size, c, kInk, label);
    if (selected) {
        ImVec2 pa = ShellPoint(f, kPlate[0], kPlate[1]), pb = ShellPoint(f, kPlate[2], kPlate[3]);
        dl->AddRectFilled(pa, pb, Rgba(0, 0, 0));
        float big = 30.0f * unit;
        const char* title = "PC Options";
        float fit = (pb.x - pa.x) * 0.86f / std::max(TextSize(big, title).x, 1.0f);
        if (fit < 1) big *= fit;
        TextC(dl, big, {(pa.x + pb.x) / 2, (pa.y + pb.y) / 2}, kWhite, title);
    }
}

void DrawPage(ImDrawList* dl, const Frame& f) {
    std::vector<Row> rows = Rows(g_tab);
    g_hits.clear();
    float u = f.h / 448.0f;  // one shell unit
    dl->AddRectFilled({f.x, f.y}, {f.x + f.w, f.y + f.h}, Rgba(0, 0, 0, 205));
    float pw = std::min(f.w * 0.86f, f.h * 1.25f), ph = f.h * 0.84f;
    ImVec2 p0{f.x + (f.w - pw) / 2, f.y + (f.h - ph) / 2}, p1{p0.x + pw, p0.y + ph};
    dl->AddRectFilledMultiColor(p0, p1, Rgba(24, 24, 20, 250), Rgba(24, 24, 20, 250), Rgba(10, 10, 8, 250),
                                Rgba(10, 10, 8, 250));
    dl->AddRect(p0, p1, kGold, 0, 0, 2.5f * u);
    dl->AddRect({p0.x + 5 * u, p0.y + 5 * u}, {p1.x - 5 * u, p1.y - 5 * u}, kGoldDim, 0, 0, 1.0f * u);
    float pad = 24 * u;

    // title
    TextC(dl, 32 * u, {(p0.x + p1.x) / 2, p0.y + 30 * u}, kWhite, "PC Options");

    // tabs
    float ty = p0.y + 70 * u, tw = (pw - 2 * pad) / kTabCount;
    bool on_tabs = g_row < 0;
    dl->AddLine({p0.x + pad, ty + 18 * u}, {p1.x - pad, ty + 18 * u}, kGoldDim, 1.0f * u);
    for (int i = 0; i < kTabCount; i++) {
        ImVec2 c{p0.x + pad + tw * (i + 0.5f), ty};
        bool sel = i == g_tab;
        if (sel) {
            ImVec2 s = TextSize(19 * u, kTabs[i]);
            if (on_tabs) dl->AddRectFilled({c.x - tw / 2 + 4 * u, ty - 15 * u}, {c.x + tw / 2 - 4 * u, ty + 16 * u},
                                           Rgba(206, 170, 96, 48), 3 * u);
            dl->AddRectFilled({c.x - s.x / 2 - 6 * u, ty + 16 * u}, {c.x + s.x / 2 + 6 * u, ty + 19.5f * u}, kGold);
            if (on_tabs) {
                Arrow(dl, {c.x - s.x / 2 - 16 * u, c.y}, 5 * u, -1, kGold);
                Arrow(dl, {c.x + s.x / 2 + 16 * u, c.y}, 5 * u, 1, kGold);
            }
        }
        TextC(dl, 19 * u, c, sel ? kWhite : kGrey, kTabs[i]);
        g_hits.push_back({{c.x - tw / 2, ty - 16 * u}, {c.x + tw / 2, ty + 20 * u}, kHitTab, i});
    }

    // rows
    float ry = ty + 40 * u, rh = 26 * u;
    float hy = p1.y - 62 * u;  // the note's top; its line is 8 above, and the rows end 6 above that
    float rows_end = hy - 14 * u;
    g_visible_rows = std::max(int((rows_end - ry) / rh), 1);
    int kVisibleRows = g_visible_rows;
    g_scroll = std::clamp(g_scroll, std::max(g_row, 0) - kVisibleRows + 1, std::max(g_row, 0));
    dl->PushClipRect({p0.x, ry - 2 * u}, {p1.x, rows_end}, true);
    float vx = p1.x - pad;  // values end here
    int first = std::clamp(g_scroll, 0, std::max(int(rows.size()) - kVisibleRows, 0));
    int last = std::min(first + kVisibleRows, int(rows.size()));
    for (int i = first; i < last; i++) {
        const Row& r = rows[size_t(i)];
        float y = ry + (i - first) * rh;
        bool focus = i == g_row;
        if (focus) {
            dl->AddRectFilledMultiColor({p0.x + pad - 8 * u, y}, {p1.x - pad + 8 * u, y + rh - 3 * u},
                                        Rgba(206, 170, 96, 70), Rgba(206, 170, 96, 18), Rgba(206, 170, 96, 18),
                                        Rgba(206, 170, 96, 70));
            dl->AddRectFilled({p0.x + pad - 8 * u, y}, {p0.x + pad - 5 * u, y + rh - 3 * u}, kGold);
        }
        float cy = y + (rh - 3 * u) / 2, size = 17 * u;
        g_hits.push_back({{p0.x + pad - 8 * u, y}, {p1.x - pad + 8 * u, y + rh - 3 * u}, kHitRow, i});
        ImVec2 ls = TextSize(size, r.label.c_str());
        Text(dl, size, {p0.x + pad + (4 + r.indent) * u, cy - ls.y / 2}, focus ? kWhite : Rgba(206, 200, 186), r.label.c_str());
        std::string v = r.value ? r.value() : std::string();
        ImVec2 vs = TextSize(size, v.c_str());
        float right = vx - (r.change ? 16 * u : 0);
        if (r.fill) {  // slider: a bar left of the number
            float bw = 120 * u, bx1 = right - 52 * u, bx0 = bx1 - bw;
            dl->AddRectFilled({bx0, cy - 3 * u}, {bx1, cy + 3 * u}, Rgba(60, 56, 48));
            dl->AddRectFilled({bx0, cy - 3 * u}, {bx0 + bw * r.fill(), cy + 3 * u}, focus ? kGold : kGoldDim);
            dl->AddCircleFilled({bx0 + bw * r.fill(), cy}, 5 * u, focus ? kWhite : kGrey);
            g_hits.push_back({{bx0, y}, {bx1, y + rh - 3 * u}, kHitBar, i});
        }
        bool capturing = g_tab == 3 && g_capture == i;
        Text(dl, size, {right - vs.x, cy - vs.y / 2}, capturing ? kGold : focus ? kWhite : kGrey, v.c_str());
        if (focus && r.change) {
            float lx = right - vs.x - (r.fill ? 186 * u : 12 * u);
            Arrow(dl, {lx, cy}, 4.5f * u, -1, kGold);
            Arrow(dl, {vx - 4 * u, cy}, 4.5f * u, 1, kGold);
            g_hits.push_back({{lx - 10 * u, y}, {lx + 8 * u, y + rh - 3 * u}, kHitLess, i});
            g_hits.push_back({{vx - 12 * u, y}, {vx + 8 * u, y + rh - 3 * u}, kHitMore, i});
        }
    }
    dl->PopClipRect();
    if (first > 0) {
        Arrow(dl, {(p0.x + p1.x) / 2, ry - 6 * u}, 4 * u, -2, kGoldDim);
        g_hits.push_back({{(p0.x + p1.x) / 2 - 20 * u, ry - 12 * u}, {(p0.x + p1.x) / 2 + 20 * u, ry - 1 * u}, kHitScrollUp});
    }
    if (last < int(rows.size())) {
        Arrow(dl, {(p0.x + p1.x) / 2, rows_end - 1 * u}, 4 * u, 2, kGoldDim);
        g_hits.push_back({{(p0.x + p1.x) / 2 - 20 * u, rows_end - 6 * u}, {(p0.x + p1.x) / 2 + 20 * u, rows_end + 5 * u},
                          kHitScrollDown});
    }

    // the focused row's note
    dl->AddLine({p0.x + pad, hy - 8 * u}, {p1.x - pad, hy - 8 * u}, kGoldDim, 1.0f * u);
    const char* help = g_row < 0 ? "Left and right choose a page. Changes apply at once and are saved to "
                                   "settings.toml when you leave."
                                 : rows[size_t(std::min(g_row, int(rows.size()) - 1))].help.c_str();
    dl->AddText(g_font ? g_font : ImGui::GetFont(), 14 * u, {p0.x + pad, hy}, Rgba(176, 170, 156), help, nullptr,
                pw - 2 * pad);

    // the buttons, as the game's menus show them
    float fy = p1.y - 20 * u, fs = 15 * u, x = p0.x + pad;
    auto hint = [&](int arrows, const char* key, const char* what, HitKind kind = kHitRow) {
        float x0 = x;
        if (arrows == 1) {
            Arrow(dl, {x + 5 * u, fy - 4 * u}, 4 * u, -2, kGold);
            Arrow(dl, {x + 5 * u, fy + 5 * u}, 4 * u, 2, kGold);
            x += 16 * u;
        } else if (arrows == 2) {
            Arrow(dl, {x + 4 * u, fy}, 4 * u, -1, kGold);
            Arrow(dl, {x + 15 * u, fy}, 4 * u, 1, kGold);
            x += 26 * u;
        } else {
            ImVec2 s = TextSize(fs * 0.8f, key);
            dl->AddRect({x, fy - s.y / 2 - 2 * u}, {x + s.x + 8 * u, fy + s.y / 2 + 2 * u}, kGold, 3 * u, 0, 1.0f * u);
            TextC(dl, fs * 0.8f, {x + s.x / 2 + 4 * u, fy}, kGold, key);
            x += s.x + 14 * u;
        }
        ImVec2 s = TextSize(fs, what);
        Text(dl, fs, {x, fy - s.y / 2}, kWhite, what);
        if (kind != kHitRow) g_hits.push_back({{x0 - 4 * u, fy - 11 * u}, {x + s.x + 6 * u, fy + 11 * u}, kind});
        x += s.x + 22 * u;
    };
    hint(1, nullptr, "BROWSE");
    hint(2, nullptr, "CHANGE");
    hint(0, "ENTER", "SELECT", kHitSelect);
    hint(0, "ESC", "GO BACK", kHitBack);
}

}  // namespace

void Init() {
    g_volume = std::min(g_volume, 100u);
    audio::SetVolume(g_volume / 100.0f);
}

void Window() {
    // a system font for the page; ImGui's own stays the default for anything else
    ImGuiIO& io = ImGui::GetIO();
    if (io.Fonts->Fonts.empty()) io.Fonts->AddFontDefault();
    wchar_t dir[MAX_PATH];
    UINT n = GetWindowsDirectoryW(dir, MAX_PATH);
    if (!n || n >= MAX_PATH) return;
    for (const wchar_t* name : {L"\\Fonts\\bahnschrift.ttf", L"\\Fonts\\segoeui.ttf", L"\\Fonts\\arial.ttf"}) {
        std::filesystem::path path = std::wstring(dir) + name;
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) continue;
        ImFontConfig cfg;
        cfg.OversampleH = 2;
        g_font = io.Fonts->AddFontFromFileTTF(path.string().c_str(), 48.0f, &cfg);
        if (g_font) break;
    }
    if (!g_font) LOGW("pc menu: no system font, the page uses ImGui's");
}

// "Quit the game?", over the main menu
void DrawQuit(ImDrawList* dl, const Frame& f) {
    float u = f.h / 448.0f;
    dl->AddRectFilled({f.x, f.y}, {f.x + f.w, f.y + f.h}, Rgba(0, 0, 0, 150));
    ImVec2 c{f.x + f.w / 2, f.y + f.h / 2};
    ImVec2 p0{c.x - 130 * u, c.y - 62 * u}, p1{c.x + 130 * u, c.y + 62 * u};
    dl->AddRectFilledMultiColor(p0, p1, Rgba(24, 24, 20, 250), Rgba(24, 24, 20, 250), Rgba(10, 10, 8, 250),
                                Rgba(10, 10, 8, 250));
    dl->AddRect(p0, p1, kGold, 0, 0, 2.5f * u);
    dl->AddRect({p0.x + 5 * u, p0.y + 5 * u}, {p1.x - 5 * u, p1.y - 5 * u}, kGoldDim, 0, 0, 1.0f * u);
    TextC(dl, 26 * u, {c.x, p0.y + 36 * u}, kWhite, "Quit the game?");
    const char* names[] = {"Yes", "No"};
    g_hits.clear();
    for (int i = 0; i < 2; i++) {
        bool sel = (i == 0) == g_quit_yes;
        ImVec2 bc{c.x + (i == 0 ? -55 : 55) * u, p1.y - 34 * u};
        ImVec2 b0{bc.x - 40 * u, bc.y - 15 * u}, b1{bc.x + 40 * u, bc.y + 15 * u};
        g_hits.push_back({b0, b1, i == 0 ? kHitYes : kHitNo});
        if (sel) {
            float pulse = 0.8f + 0.2f * std::sin(float(ImGui::GetTime()) * 4.0f);
            dl->AddRectFilled(b0, b1, Rgba(206, 170, 96, int(80 * pulse)), 3 * u);
            dl->AddRect(b0, b1, kGold, 3 * u, 0, 1.5f * u);
        } else {
            dl->AddRect(b0, b1, kGoldDim, 3 * u, 0, 1.0f * u);
        }
        TextC(dl, 20 * u, bc, sel ? kWhite : kGrey, names[i]);
    }
}

namespace {

// a slider row to the value nearest a point along its bar (0 to 1)
void SetFill(const Row& r, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    for (int n = 0; n < 200; n++) {
        float before = r.fill();
        int dir = t > before ? 1 : -1;
        r.change(dir);
        float after = r.fill();
        if (after == before) break;  // at an end
        if ((dir > 0 && after >= t) || (dir < 0 && after <= t)) {
            if (std::abs(before - t) < std::abs(after - t)) r.change(-dir);  // the nearer of the two
            break;
        }
    }
}

// the pointer on the page and the quit question (render thread, under g_lock): hovering focuses a row or a button,
// a left click acts as Enter on it (or on an arrow, a slider's bar, a tab, the SELECT and GO BACK hints), a right
// click goes back, the wheel browses
void Mouse() {
    float x = 0, y = 0;
    bool have = menumouse::Pointer(x, y);
    bool moved = menumouse::Moved();
    int left = menumouse::TakeLeftClicks(), right = menumouse::TakeRightClicks(), wheel = menumouse::TakeWheel();
    if (g_capture >= 0) return;  // a key is being bound: the buttons are keys then (Message)
    const Hit* hit = have ? HitAt(x, y) : nullptr;
    if (g_quit) {
        if (hit && moved && (hit->kind == kHitYes || hit->kind == kHitNo)) g_quit_yes = hit->kind == kHitYes;
        if (left && hit && hit->kind == kHitYes) {
            LOGR("pc menu: quit from the main menu");
            PostMessageW(static_cast<HWND>(app::Window()), WM_CLOSE, 0, 0);
        } else if ((left && hit && hit->kind == kHitNo) || right) {
            g_quit = false;
        }
        return;
    }
    if (!g_open) return;
    std::vector<Row> rows = Rows(g_tab);
    bool on_row = hit && hit->kind >= kHitRow && hit->kind <= kHitBar && hit->index < int(rows.size());
    if (hit && moved) {
        if (hit->kind == kHitTab) g_row = -1;
        else if (on_row) g_row = hit->index;
    }
    if (left && hit) {
        const Row* r = on_row ? &rows[size_t(hit->index)] : nullptr;
        if (r) g_row = hit->index;
        switch (hit->kind) {
            case kHitTab:
                g_tab = hit->index;
                g_row = -1;
                g_scroll = 0;
                break;
            case kHitLess:
            case kHitMore:
                if (r && r->change) r->change(hit->kind == kHitLess ? -1 : 1);
                break;
            case kHitBar:
                if (r && r->fill && r->change) SetFill(*r, (x - hit->a.x) / std::max(hit->b.x - hit->a.x, 1.0f));
                break;
            case kHitRow:
            case kHitSelect:
                PageInput(kAccept);
                break;
            case kHitBack:
                Close();
                return;
            case kHitScrollUp:
            case kHitScrollDown:
                g_scroll += hit->kind == kHitScrollUp ? -1 : 1;
                g_row = std::clamp(g_row, g_scroll, g_scroll + g_visible_rows - 1);
                break;
            default:
                break;
        }
    }
    if (right) {
        Close();
        return;
    }
    for (; wheel != 0; wheel += wheel > 0 ? -1 : 1) PageInput(wheel > 0 ? kUp : kDown);
}

}  // namespace

void Ui() {
    std::lock_guard guard(g_lock);
    if (!kernel::g_base) return;
    Frame f = GameFrame();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    if (g_quit) DrawQuit(dl, f);
    else if (g_open) DrawPage(dl, f);
    else if (g_on_options) DrawEntry(dl, f, g_selected);
    if (g_quit || g_open) Mouse();
}

uint32_t ScreenObject() { return g_screen; }
bool Overlay() { return g_open || g_quit; }
const float* BoxRect() { return kBox; }
bool BoxSelected() { return g_selected; }

void SelectBox(bool on) {
    std::lock_guard guard(g_lock);
    if (on && !g_on_options) return;
    g_selected = on;
}

void OpenPage() {
    std::lock_guard guard(g_lock);
    if (!g_on_options) return;
    g_selected = true;
    g_open = true;
    g_tab = 0;
    g_row = -1;
    g_scroll = 0;
    g_changed = false;
}

void OpenPagePaused() {
    std::lock_guard guard(g_lock);
    if (menumouse::PauseIndex() < 0) return;
    g_open = true;
    g_tab = 0;
    g_row = -1;
    g_scroll = 0;
    g_changed = false;
}

void AskQuit() {
    std::lock_guard guard(g_lock);
    g_quit = true;
    g_quit_yes = false;
}

void Pad(int port, input::Pad& pad) {
    if (port != 0) {
        if (g_open || g_selected || g_quit || menumouse::PauseOptions())
            Clear(pad);  // no other controller works the game's menu meanwhile
        return;
    }
    std::lock_guard guard(g_lock);
    ShellState shell = ReadShell();
    g_on_options = shell.options;
    static bool hold = false;  // the game gets nothing until every button the page took is let go
    uint32_t held = Buttons(pad) | (g_open || g_quit ? Keys() : 0);
    // a key being bound is not a menu button
    uint32_t pressed = g_open && g_capture >= 0 ? 0 : Pressed(held);

    if (g_quit && !shell.main) g_quit = false;  // the main menu went (its own dialog, the attract movie)
    if (g_quit) {
        if (pressed & (kLeft | kRight | kUp | kDown)) g_quit_yes = !g_quit_yes;
        if ((pressed & kAccept) && g_quit_yes) {
            LOGR("pc menu: quit from the main menu");
            PostMessageW(static_cast<HWND>(app::Window()), WM_CLOSE, 0, 0);  // the host's own clean exit
        } else if (pressed & (kAccept | kBack | kStart)) {
            g_quit = false;
            hold = true;
        }
        Clear(pad);
        return;
    }
    if (shell.main && !g_open && !hold && (pressed & kBack)) {
        g_quit = true;
        g_quit_yes = false;
        // the question also reads the keys themselves (Keys): Escape, which opened it as B, would be a new Start
        // there and answer No at once
        Swallow();
        Clear(pad);
        return;
    }
    if (g_open) {
        if (g_capture >= 0) {
            if (int key = g_captured_key.exchange(0)) {
                if (key > 0) {
                    kbm::SetKeys(g_capture, {key});
                    g_changed = true;
                }
                g_capture = -1;
                Swallow();
            }
        } else {
            PageInput(pressed);
        }
        if (!g_open) hold = true;
        Clear(pad);
        return;
    }
    // the pause page: OPTIONS sits between CONTINUE and QUIT. The browse buttons go through it (menu_mouse.cpp moves
    // the game's highlight); while it is highlighted Enter opens the page, Backspace goes back to CONTINUE and Escape
    // resumes the game, and the game gets nothing else
    if (menumouse::PauseIndex() >= 0 && !hold) {
        bool options = menumouse::PauseOptions();
        uint32_t browse = pressed & (kUp | kDown | kLeft | kRight);
        if (browse) {
            menumouse::PauseRequest(browse & (kUp | kLeft) ? menumouse::kPauseBack : menumouse::kPauseForward);
            hold = true;
            Clear(pad);
            return;
        }
        if (options) {
            if (pressed & kAccept) {
                g_open = true;
                g_tab = 0;
                g_row = -1;
                g_scroll = 0;
                g_changed = false;
                hold = true;
            } else if (pressed & kBack) {
                menumouse::PauseRequest(menumouse::kPauseToContinue);
                hold = true;
            } else if (pressed & kStart) {
                menumouse::PauseRequest(menumouse::kPauseResume);
                hold = true;
            }
            Clear(pad);
            return;
        }
    }
    // the PC box is the stop after the Controller box when browsing left and right: Right from the Controller box
    // lands on it, Right again goes on to the game's next box; Left back from that box lands on it too (the game
    // moves to the Controller box, which is taken as the PC box at once), and Left goes on to the Controller box
    static Clock::time_point left_until{};  // a Left from another box: the Controller box it reaches is the PC box
    bool on_controller = shell.options && shell.item == kControllerItem;
    if (g_selected && !on_controller) g_selected = false;
    if (g_selected) {
        if (pressed & kAccept) {
            g_open = true;
            g_tab = 0;
            g_row = -1;
            g_scroll = 0;
            g_changed = false;
        } else if (pressed & kRight) {
            g_selected = false;  // the game gets this press and moves on from the Controller box
            return;
        } else if (pressed & (kDown | kLeft | kBack | kStart)) {
            g_selected = false;
            hold = true;
        }
        Clear(pad);
        return;
    }
    if (shell.options && !on_controller && (pressed & kLeft) && !hold)
        left_until = Clock::now() + std::chrono::milliseconds(700);
    if (on_controller && Clock::now() < left_until) {
        left_until = {};
        g_selected = true;
        hold = true;
        Clear(pad);
        return;
    }
    if (!shell.options) left_until = {};
    if (on_controller && (pressed & (kRight | kUp))) {
        g_selected = true;
        Clear(pad);
        return;
    }
    if (hold) {
        if (held || pad.buttons || std::any_of(std::begin(pad.analog), std::end(pad.analog), [](uint8_t v) { return v; }))
            Clear(pad);
        else
            hold = false;
    }
}

bool Message(uint32_t msg, uintptr_t wp, intptr_t lp) {
    if (!g_open || g_capture < 0) return false;
    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && (lp & (1 << 30))) return true;  // a held key repeating
    if ((msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && wp == VK_ESCAPE) {
        g_captured_key = -1;
        return true;
    }
    if (int key = kbm::KeyFromMessage(msg, wp, lp)) {
        g_captured_key = key;
        return true;
    }
    return false;
}

void SafeAreaComputed(uint32_t screen) {
    static bool told;
    if (!told) {
        told = true;
        LOGI("pc menu: screen object %08X, %ux%u, TV safe area %s", screen, R32(screen + 0x58), R32(screen + 0x5C),
             g_tv_safe_area ? "on" : "off");
    }
    g_screen = screen;
    WriteSafeArea(screen);
}

ImFont* Font() { return g_font ? g_font : ImGui::GetFont(); }

}  // namespace pcmenu
