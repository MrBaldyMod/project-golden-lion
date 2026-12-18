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
#include <map>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <wincodec.h>
#include <wrl/client.h>

#include <imgui.h>

#include "app/app.h"
#include "audio/audio.h"
#include "core/log.h"
#include "blood.h"
#include "corpses.h"
#include "decals.h"
#include "fov.h"
#include "fps_display.h"
#include "movie_subtitles.h"
#include "subtitles.h"
#include "movies.h"
#include "widescreen.h"
#include "kbm.h"
#include "level_stats.h"
#include "lighting.h"
#include "smaa.h"
#include "kernel/kernel.h"
#include "menu_mouse.h"
#include "mohf_version.h"

namespace pcmenu {

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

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
        {"", "anisotropic_filtering", std::to_string(s.aniso)},
        {"", "async_shaders", s.async_shaders ? "true" : "false"},
        {"", "skip_intros", movies::g_skip_intros ? "true" : "false"},
        {"", "subtitles", subtitles::g_enabled ? "true" : "false"},
        {"", "movie_subtitles", moviesubs::g_enabled ? "true" : "false"},
        {"", "fps_cap", std::to_string(s.fps_cap)},
        {"", "vsync", s.vsync ? "true" : "false"},
        {"", "show_fps", fpsdisplay::g_enabled ? "true" : "false"},
        {"", "fps_top_right", fpsdisplay::g_top_right ? "true" : "false"},
        {"", "level_stats", levelstats::g_enabled ? "true" : "false"},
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
        {"", "smaa", smaa::g_enabled ? "true" : "false"},
        {"", "taa", smaa::g_taa ? "true" : "false"},
        {"", "taa_sharpen", std::to_string(smaa::g_sharpen)},
        {"", "contact_shadows", lighting::g_shadows ? "true" : "false"},
        {"", "volumetric_fog", lighting::g_vfog ? "true" : "false"},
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
// A panel drawn over the game in the middle of the window, at the same share of its height on any screen (the art is
// 2400 x 1600, resources\menu\panel.png; the level shows around it): categories on the left, the chosen category's
// options on the right (scrolling), the focused option's description below them and the version at the top left.

enum class Kind { Choice, Toggle, Slider, Key, Button, Header };

struct Row {
    Kind kind = Kind::Choice;
    std::string label;
    std::string help;
    std::function<std::string()> value;  // Choice, Slider and Key: the text shown
    std::function<bool()> on;            // Toggle: its state
    std::function<float()> fill;         // Slider: its position, 0..1
    std::function<void(int)> change;     // Left (-1) or Right (+1); null for none
    std::function<void()> activate;      // Enter or a click on the row; null: as Right
    bool child = false;                  // belongs to the row above it: indented
    std::function<bool()> active;        // a child's parent is on (null: always); dimmed while not, still changeable
    int action = -1;                     // Key: the action (kbm)
};

bool g_changed = false;
std::atomic<bool> g_save_soon{false};  // SaveSoon

Row Choice(std::string label, std::string help, std::function<std::string()> value, std::function<void(int)> change) {
    Row r;
    r.label = std::move(label);
    r.help = std::move(help);
    r.value = std::move(value);
    r.change = std::move(change);
    return r;
}

Row Slider(std::string label, std::string help, std::function<std::string()> value, std::function<float()> fill,
           std::function<void(int)> change) {
    Row r = Choice(std::move(label), std::move(help), std::move(value), std::move(change));
    r.kind = Kind::Slider;
    r.fill = std::move(fill);
    r.activate = [] {};  // Enter does nothing on a slider
    return r;
}

// a flag: Left sets it off, Right on, Enter or a click flips it. after: run after each change
Row Flag(std::string label, std::string help, bool* flag, std::function<void()> after) {
    Row r;
    r.label = std::move(label);
    r.help = std::move(help);
    r.on = [flag] { return std::atomic_ref<bool>(*flag).load(); };
    auto set = [flag, after](bool v) {
        if (std::atomic_ref<bool>(*flag).load() == v) return;
        std::atomic_ref<bool>(*flag).store(v);
        if (after) after();
        g_changed = true;
    };
    r.change = [set](int dir) { set(dir > 0); };
    r.activate = [flag, set] { set(!std::atomic_ref<bool>(*flag).load()); };
    return r;
}

// an on/off switch
Row Toggle(std::string label, std::string help, bool* flag, std::function<void()> after = {}) {
    Row r = Flag(std::move(label), std::move(help), flag, std::move(after));
    r.kind = Kind::Toggle;
    return r;
}

// a flag shown as two named choices: off (left) and on (right)
Row Pair(std::string label, std::string help, bool* flag, const char* off, const char* on,
         std::function<void()> after = {}) {
    Row r = Flag(std::move(label), std::move(help), flag, std::move(after));
    r.value = [flag, off, on] { return std::string(std::atomic_ref<bool>(*flag).load() ? on : off); };
    return r;
}

Row Header(std::string label) {
    Row r;
    r.kind = Kind::Header;
    r.label = std::move(label);
    return r;
}

Row Child(Row r, std::function<bool()> active) {
    r.child = true;
    r.active = std::move(active);
    return r;
}

bool Focusable(const Row& r) { return r.kind != Kind::Header; }

const char* kCategories[] = {"General", "Display", "Graphics", "Audio", "Controls", "Experimental"};
constexpr int kCategoryCount = 6;
const char* kCategoryHelp[] = {
    "The field of view, the frame rate counter and the intro movies.",
    "The window, the frame rate, widescreen and the TV border.",
    "Resolution, brightness, anti-aliasing, texture filtering and shaders; bullet holes, blood and bodies.",
    "The volume and the speakers.",
    "Mouse and walking speed, and the key for each action.",
    "New lighting the original game does not have: god rays and fog, light from explosions, gunfire and fires, "
    "shadows and ambient occlusion. Still being worked on.",
};
const char* kSaved = "  Changes apply at once and are saved to settings.toml when you leave.";

std::atomic<bool> g_quit{false};  // the quit question is up (Backspace on the main menu)
bool g_quit_yes = false;           // its choice; No first

std::recursive_mutex g_lock;  // the page's state: the game's thread (input) and the renderer's (drawing)
std::atomic<bool> g_on_options{false};
std::atomic<bool> g_selected{false};  // the PC box is highlighted
std::atomic<bool> g_open{false};      // the page is up
int g_cat = 0;          // the category shown
bool g_in_list = false; // the focus: false the categories, true the options
int g_row = 0;          // the focused option
float g_scroll = 0;     // the options' scroll, in panel units: wanted
float g_shown = 0;      //   and drawn (eased toward it)
bool g_follow = false;  // scroll the focused option into view (it was moved by a key or a button)
std::atomic<int> g_capture{-1};      // the action whose key is being changed, -1 none
std::atomic<int> g_captured_key{0};  // from Message: a key code, -1 cancelled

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

bool Flag(bool& b) { return std::atomic_ref<bool>(b).load(); }

std::vector<Row> Rows(int cat) {
    std::vector<Row> rows;
    app::Settings& s = app::Get();
    switch (cat) {
        case 0:  // General
            rows.push_back(Choice(
                "Field of view",
                "How wide the view is in play, in horizontal degrees. 70 is the game's own. Aiming and scopes zoom in "
                "from it; a scope at full zoom is unchanged.",
                [] { return std::to_string(fov::Degrees()) + (fov::Degrees() == fov::kDefault ? " (default)" : ""); },
                [](int dir) {
                    int v = std::clamp(int(fov::Degrees()) + dir * 5, int(fov::kMin), int(fov::kMax));
                    if (uint32_t(v) == fov::g_fov) return;
                    fov::g_fov = uint32_t(v);
                    g_changed = true;
                }));
            rows.push_back(Toggle("Fixed FOV in scenes",
                                  "On: cutscenes and mounted guns show the game's own 70, then your field of view "
                                  "comes back. Off: your field of view everywhere.",
                                  &fov::g_fixed));
            rows.push_back(Child(Toggle("Mounted guns only",
                                        "On: only mounted guns show 70; cutscenes keep your field of view. Does "
                                        "nothing while Fixed FOV in scenes is off.",
                                        &fov::g_fixed_guns_only),
                                 [] { return Flag(fov::g_fixed); }));
            rows.push_back(Toggle("FPS counter",
                                  "Shows the frames a second and the time each frame takes, in a corner of the screen.",
                                  &fpsdisplay::g_enabled));
            rows.push_back(Toggle("Level stats",
                                  "Shows your health and the share of the level's enemies killed while playing. A "
                                  "level gives a gold star for 95% of its enemies killed and 75% health or more at "
                                  "the end; each turns green when met. Enemies that arrive later (alarms, "
                                  "reinforcements) don't raise the level's count, and killing them counts.",
                                  &levelstats::g_enabled));
            {
                // for both rows above, so not indented under either; dimmed while both are off
                Row r = Pair("Metrics location", "The corner the FPS counter and level stats show in.",
                             &fpsdisplay::g_top_right, "Top left", "Top right");
                r.active = [] { return Flag(fpsdisplay::g_enabled) || Flag(levelstats::g_enabled); };
                rows.push_back(std::move(r));
            }
            rows.push_back(Toggle("Skip intros",
                                  "Goes straight to the main menu at launch, without the EA logo, title and intro "
                                  "movies. Takes effect at the next launch.",
                                  &movies::g_skip_intros));
            rows.push_back(Toggle("Subtitles",
                                  "Subtitles for the dialogue. The same switch as Subtitles in the game's Options: "
                                  "changing one changes the other.",
                                  &subtitles::g_enabled));
            rows.push_back(Child(Toggle("Movie subtitles",
                                        "Subtitles over the intro, the mission briefings and the other movies, from "
                                        "resources\\subtitles\\movies (one .srt file a movie). Does nothing while "
                                        "Subtitles is off.",
                                        &moviesubs::g_enabled),
                                 [] { return Flag(subtitles::g_enabled); }));
            break;
        case 1:  // Display
            rows.push_back(Choice("Display mode", "Fullscreen, a borderless window over the desktop, or a window.",
                                  [&s] {
                                      const char* n[] = {"Fullscreen", "Borderless", "Windowed"};
                                      return std::string(n[uint32_t(s.display_mode) % 3]);
                                  },
                                  [&s](int dir) {
                                      int m = std::clamp(int(s.display_mode) + dir, 0, 2);
                                      if (m == int(s.display_mode)) return;
                                      s.display_mode = app::DisplayMode(m);
                                      app::ApplyDisplay();
                                      g_changed = true;
                                  }));
            rows.push_back(Toggle("Vertical sync", "Waits for the monitor's refresh: no tearing.", &s.vsync));
            rows.push_back(Choice("Frame rate limit",
                                  "The most frames a second in play. The console ran at 60. Menus stay at 60, or 30. "
                                  "With vertical sync on, the monitor's refresh rate is the most.",
                                  [&s] {
                                      if (s.fps_cap == 0) return std::string("Unlocked");
                                      if (s.fps_cap == app::kFpsCapRefresh) return std::string("Monitor refresh");
                                      return std::to_string(s.fps_cap) + " FPS";
                                  },
                                  [&s](int dir) {
                                      uint32_t v = s.fps_cap;
                                      Cycle(v, std::vector<uint32_t>{30, 60, 90, 120, 144, 165, 240, 0}, dir);
                                      if (v != s.fps_cap) {
                                          s.fps_cap = v;
                                          g_changed = true;
                                      }
                                  }));
            rows.push_back(Pair("Widescreen",
                                "16:9 shows more to the sides in play, with the same height and nothing stretched; "
                                "the HUD and menus keep their shape in the middle. 4:3 is the console's picture with "
                                "bars at the sides. Needs a monitor or window 3:2 or wider.",
                                &widescreen::g_enabled, "4:3", "16:9"));
            rows.push_back(Child(Pair("HUD position",
                                      "With 16:9: Edges puts the compass and the ammo at the sides of the screen, "
                                      "Centre keeps the whole HUD in the middle, as on a 4:3 screen.",
                                      &widescreen::g_hud_edges, "Centre", "Edges"),
                                 [] { return Flag(widescreen::g_enabled); }));
            rows.push_back(Toggle("TV safe area",
                                  "On, menus and the HUD keep the console's 2.5% border for TVs. Off, they fill the "
                                  "screen.",
                                  &g_tv_safe_area, [] { WriteSafeArea(g_screen); }));
            break;
        case 2:  // Graphics
            rows.push_back(Choice("Render resolution",
                                  "The 3D picture's resolution, as a share of the screen's height. 100% matches the "
                                  "screen; above it renders larger and shrinks to fit (sharper, slower), below it "
                                  "renders smaller (faster, softer).",
                                  [&s] {
                                      // RenderScale is the guest height's multiplier: 480 lines times it are those drawn
                                      int lines = int(app::RenderScale(480) * 480.0f + 0.5f);
                                      return std::to_string(s.render_percent) + "% (" + std::to_string(lines) + "p)";
                                  },
                                  [&s](int dir) {
                                      uint32_t v = s.render_percent;
                                      Cycle(v, std::vector<uint32_t>{50, 75, 100, 125, 150, 200}, dir);
                                      if (v == s.render_percent) return;
                                      // the renderer reads it after each present and remakes its targets on a change
                                      std::atomic_ref<uint32_t>(s.render_percent).store(v);
                                      g_changed = true;
                                  }));
            rows.push_back(Slider("Gamma",
                                  "Brightens the dark and middle tones, for dark levels, and keeps black and white as "
                                  "they are. 1.00 is the game's own picture; higher is brighter.",
                                  [&s] { return Num(s.gamma, 2); },
                                  [&s] { return (s.gamma - app::kGammaMin) / (app::kGammaMax - app::kGammaMin); },
                                  [&s](int dir) {
                                      float v = std::round(s.gamma * 20.0f + dir) / 20.0f;  // steps of 0.05
                                      v = std::clamp(v, app::kGammaMin, app::kGammaMax);
                                      if (v == s.gamma) return;
                                      // the renderer compares it at each present and remakes its lookup on a change
                                      std::atomic_ref<float>(s.gamma).store(v);
                                      g_changed = true;
                                  }));
            rows.push_back(Choice("Anti-aliasing",
                                  "SMAA smooths the jagged edges of the world and the weapon in play. SMAA + TAA also "
                                  "blends each frame with the last ones, which calms the shimmer of thin edges as you "
                                  "move, a little softer (sharpened after). The HUD and menus stay as they are.",
                                  [] {
                                      return std::string(!smaa::g_enabled ? "Off"
                                                         : smaa::g_taa    ? "SMAA + TAA"
                                                                          : "SMAA");
                                  },
                                  [](int dir) {
                                      uint32_t v = !smaa::g_enabled ? 0 : smaa::g_taa ? 2 : 1;
                                      uint32_t was = v;
                                      Cycle(v, std::vector<uint32_t>{0, 1, 2}, dir);
                                      if (v == was) return;
                                      std::atomic_ref<bool>(smaa::g_enabled).store(v != 0);
                                      std::atomic_ref<bool>(smaa::g_taa).store(v == 2);
                                      g_changed = true;
                                  }));
            rows.push_back(Child(Slider("Sharpening",
                                        "How much the picture is sharpened after TAA. 0% leaves it as TAA blends it.",
                                        [] { return std::to_string(smaa::g_sharpen) + "%"; },
                                        [] { return smaa::g_sharpen / 100.0f; },
                                        [](int dir) {
                                            int v = std::clamp(int(smaa::g_sharpen) + dir * 10, 0, 100);
                                            std::atomic_ref<uint32_t>(smaa::g_sharpen).store(uint32_t(v));
                                            g_changed = true;
                                        }),
                                 [] { return Flag(smaa::g_enabled) && Flag(smaa::g_taa); }));
            rows.push_back(Toggle("Async shaders",
                                  "On: shaders seen for the first time in play are made in the background, so the "
                                  "game doesn't stutter; an object may be missing for a moment the first time it "
                                  "appears. Off: the game waits for each one (a short stutter, nothing missing).",
                                  &s.async_shaders));
            rows.push_back(Choice("Texture filtering",
                                  "Anisotropic filtering keeps textures sharp on surfaces seen at a shallow angle "
                                  "(floors, roads, fences far off). Off is the game's own filtering.",
                                  [&s] {
                                      uint32_t v = std::atomic_ref<uint32_t>(s.aniso).load();
                                      return v ? std::to_string(v) + "x" : std::string("Off");
                                  },
                                  [&s](int dir) {
                                      uint32_t v = s.aniso;
                                      Cycle(v, std::vector<uint32_t>{0, 2, 4, 8, 16}, dir);
                                      if (v == s.aniso) return;
                                      // the renderer reads it for each draw's samplers
                                      std::atomic_ref<uint32_t>(s.aniso).store(v);
                                      g_changed = true;
                                  }));
            rows.push_back(Choice("Bullet holes",
                                  "Bullet holes kept before the oldest go. 512 is the game's own. A change takes "
                                  "effect at the next level start or load.",
                                  [] {
                                      return std::to_string(decals::g_max) +
                                             (decals::g_max == decals::kDefaultMax ? " (default)" : "");
                                  },
                                  [](int dir) {
                                      uint32_t v = decals::g_max;
                                      Cycle(v, std::vector<uint32_t>{512, 1024, 2048, 4096}, dir);
                                      if (v == decals::g_max) return;
                                      decals::g_max = v;
                                      g_changed = true;
                                  }));
            rows.push_back(Toggle("Blood",
                                  "Blood splats on walls and the ground near soldiers hit by bullets. Off, none are "
                                  "made and those already there go.",
                                  &blood::g_enabled));
            rows.push_back(Child(Choice("Blood splats",
                                        "Blood splats kept before the oldest go. A change takes effect at the next "
                                        "level start or load.",
                                        [] {
                                            return std::to_string(blood::g_splats_kept) +
                                                   (blood::g_splats_kept == blood::kSplatsDefault ? " (default)" : "");
                                        },
                                        [](int dir) {
                                            uint32_t v = blood::g_splats_kept;
                                            Cycle(v, std::vector<uint32_t>{128, 256, 512}, dir);
                                            if (v == blood::g_splats_kept) return;
                                            blood::g_splats_kept = v;
                                            g_changed = true;
                                        }),
                                 [] { return Flag(blood::g_enabled); }));
            rows.push_back(Pair("Bodies",
                                "Stay: soldiers killed, friend or foe, stay where they fell, with their guns; the "
                                "oldest fade out past the limit (max_corpses in settings.toml). Fade: bodies fade "
                                "away after a few seconds, as on the console.",
                                &corpses::g_enabled, "Fade", "Stay"));
            break;
        case 3:  // Audio
            rows.push_back(Slider("Master volume", "Everything the game plays: music, effects and speech.",
                                  [] { return std::to_string(g_volume) + "%"; }, [] { return g_volume / 100.0f; },
                                  [](int dir) {
                                      int v = std::clamp(int(g_volume) + dir * 5, 0, 100);
                                      if (uint32_t(v) == g_volume) return;
                                      g_volume = uint32_t(v);
                                      audio::SetVolume(g_volume / 100.0f);
                                      g_changed = true;
                                  }));
            rows.push_back(Choice("Speakers", "Automatic follows the default sound device.",
                                  [&s] {
                                      const char* n[] = {"Automatic", "Stereo", "5.1 surround", "Mono"};
                                      return std::string(n[std::min(s.audio_output, 3u)]);
                                  },
                                  [&s](int dir) {
                                      uint32_t v = uint32_t(std::clamp(int(s.audio_output) + dir, 0, 3));
                                      if (v == s.audio_output) return;
                                      s.audio_output = v;
                                      audio::SetOutputMode(v);
                                      g_changed = true;
                                  }));
            break;
        case 4:  // Controls
            rows.push_back(Slider("Mouse sensitivity", "Look speed. The game's own Invert Y option applies.",
                                  [] { return Num(kbm::Sensitivity(), 2); },
                                  [] { return std::clamp((kbm::Sensitivity() - 0.1f) / 4.9f, 0.0f, 1.0f); },
                                  [](int dir) {
                                      float v = std::round(kbm::Sensitivity() * 20.0f + dir) / 20.0f;  // steps of 0.05
                                      v = std::clamp(v, 0.1f, 5.0f);
                                      if (v == kbm::Sensitivity()) return;
                                      kbm::SetSensitivity(v);
                                      g_changed = true;
                                  }));
            rows.push_back(Slider("Zoom sensitivity",
                                  "Mouse speed while aiming. 0% slows it as much as the game slows a controller; "
                                  "100% not at all. Scopes keep the same feel at every zoom level.",
                                  [] { return std::to_string(int(std::lround(kbm::ZoomSensitivity() * 100))) + "%"; },
                                  [] { return kbm::ZoomSensitivity(); },
                                  [](int dir) {
                                      float v = std::round(kbm::ZoomSensitivity() * 10.0f + dir) / 10.0f;
                                      v = std::clamp(v, 0.0f, 1.0f);
                                      if (v == kbm::ZoomSensitivity()) return;
                                      kbm::SetZoomSensitivity(v);
                                      g_changed = true;
                                  }));
            rows.push_back(Slider("Walk speed",
                                  "Movement speed while the Walk key is held, as a controller's stick pushed part of "
                                  "the way. Any direction.",
                                  [] { return std::to_string(kbm::WalkPercent()) + "%"; },
                                  [] { return (kbm::WalkPercent() - 10) / 80.0f; },
                                  [](int dir) {
                                      int v = std::clamp((int(kbm::WalkPercent()) / 5 + dir) * 5, 10, 90);  // steps of 5%
                                      if (v == int(kbm::WalkPercent())) return;
                                      kbm::SetWalkPercent(v);
                                      g_changed = true;
                                  }));
            rows.push_back(Header("Keybinds"));
            for (int i = 0; i < kbm::ActionCount(); i++) {
                Row r;
                r.kind = Kind::Key;
                r.action = i;
                r.label = ActionLabel(kbm::ActionName(i));
                r.help = "Enter or click, then press a key or mouse button for it. Escape keeps the old one.";
                r.value = [i] {
                    if (g_capture == i) return std::string("Press a key...");
                    std::string out;
                    for (int k : kbm::Keys(i)) out += (out.empty() ? "" : "  /  ") + std::string(kbm::KeyName(k));
                    return out.empty() ? std::string("(none)") : out;
                };
                r.activate = [i] {
                    g_captured_key = 0;
                    g_capture = i;
                };
                rows.push_back(std::move(r));
            }
            {
                Row r;
                r.kind = Kind::Button;
                r.label = "Reset all keys";
                r.help = "Back to the default keys.";
                r.activate = [] {
                    kbm::ResetKeys();
                    g_changed = true;
                };
                rows.push_back(std::move(r));
            }
            break;
        case 5:  // Experimental
            rows.push_back(Toggle("Atmosphere",
                                  "God rays from the sun and distance fog, tuned for each level "
                                  "(resources\\lighting.toml). Levels with none set look as before.",
                                  &lighting::g_atmosphere));
            rows.push_back(Toggle("Volumetric fog",
                                  "Fog in the air, thicker low down, tuned for each level (resources\\lighting.toml); "
                                  "with dynamic lights on, lamps and flashes glow in it. Levels with none set look "
                                  "as before.",
                                  &lighting::g_vfog));
            rows.push_back(Toggle("Dynamic lights",
                                  "Explosions, muzzle flashes and fires light the walls and floors around them. "
                                  "Strength per level in resources\\lighting.toml.",
                                  &lighting::g_lights));
            rows.push_back(Child(Toggle("Shadows",
                                        "Things on screen block the dynamic lights: a crate or a soldier between a "
                                        "flash and the wall behind it leaves a shadow (contact shadows, from the "
                                        "depth of the scene).",
                                        &lighting::g_shadows),
                                 [] { return Flag(lighting::g_lights); }));
            rows.push_back(Toggle("Ambient occlusion",
                                  "Shade in corners, creases and on the ground under things, from the depth of the "
                                  "scene (SSAO). Strength per level in resources\\lighting.toml.",
                                  &lighting::g_ssao));
            break;
    }
    return rows;
}

// the first option that takes the focus at or after from (dir 1), or at or before it (dir -1); -1 for none
int Focus(const std::vector<Row>& rows, int from, int dir) {
    for (int i = from; i >= 0 && i < int(rows.size()); i += dir)
        if (Focusable(rows[size_t(i)])) return i;
    return -1;
}

enum Drag { kDragNone, kDragSlider, kDragThumb };
int g_drag = kDragNone;

void SetCategory(int cat) {
    g_cat = std::clamp(cat, 0, kCategoryCount - 1);
    g_row = std::max(Focus(Rows(g_cat), 0, 1), 0);
    g_scroll = g_shown = 0;
    g_drag = kDragNone;
}

// the page opens on the first category, its focus there
void Reset() {
    g_open = true;
    g_in_list = false;
    SetCategory(0);
    g_changed = false;
}

void Close() {
    g_open = false;
    g_capture = -1;
    g_drag = kDragNone;
    if (g_changed) {
        g_changed = false;
        SaveAll();
    }
}

// ---- input ----

enum Button : uint32_t {
    kUp = 1, kDown = 2, kLeft = 4, kRight = 8, kAccept = 16, kBack = 32, kStart = 64, kPrevCat = 128, kNextCat = 256
};

uint32_t Buttons(const input::Pad& pad) {
    uint32_t m = 0;
    if (pad.buttons & 1) m |= kUp;
    if (pad.buttons & 2) m |= kDown;
    if (pad.buttons & 4) m |= kLeft;
    if (pad.buttons & 8) m |= kRight;
    if (pad.buttons & 0x10) m |= kStart;
    if (pad.analog[0] > 0x40) m |= kAccept;
    if (pad.analog[1] > 0x40) m |= kBack;
    if (pad.analog[6] > 0x40) m |= kPrevCat;  // the triggers
    if (pad.analog[7] > 0x40) m |= kNextCat;
    if (pad.ly > 20000) m |= kUp;
    if (pad.ly < -20000) m |= kDown;
    if (pad.lx < -20000) m |= kLeft;
    if (pad.lx > 20000) m |= kRight;
    return m;
}

// the page also takes the arrows, Enter, Escape, Backspace, Q and E themselves, whatever they are bound to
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
    if (down('Q')) m |= kPrevCat;
    if (down('E')) m |= kNextCat;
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

// the keyboard and the controller. In the categories: up and down choose one, right or Enter go into its options,
// Back closes. In the options: up and down browse, left and right change, Enter acts, Back returns to the
// categories. Anywhere: Escape (Start) closes, Q and E (the triggers) change the category
void PageInput(uint32_t pressed) {
    if (pressed & kStart) {
        Close();
        return;
    }
    if (pressed & (kPrevCat | kNextCat)) {
        SetCategory(g_cat + ((pressed & kNextCat) ? 1 : -1));
        g_follow = true;
        return;
    }
    std::vector<Row> rows = Rows(g_cat);
    if (!g_in_list) {
        if (pressed & kBack) {
            Close();
            return;
        }
        if (pressed & kUp) SetCategory(g_cat - 1);
        if (pressed & kDown) SetCategory(g_cat + 1);
        if ((pressed & (kRight | kAccept)) && Focus(Rows(g_cat), 0, 1) >= 0) {
            g_in_list = true;
            g_row = Focus(Rows(g_cat), 0, 1);
            g_follow = true;
        }
        return;
    }
    if (pressed & kBack) {
        g_in_list = false;
        return;
    }
    if (g_row < 0 || g_row >= int(rows.size()) || !Focusable(rows[size_t(g_row)])) g_row = Focus(rows, 0, 1);
    if (g_row < 0) {
        g_in_list = false;
        return;
    }
    if (pressed & kUp) {
        int r = Focus(rows, g_row - 1, -1);
        if (r >= 0) g_row = r;
        g_follow = true;
    }
    if (pressed & kDown) {
        int r = Focus(rows, g_row + 1, 1);
        if (r >= 0) g_row = r;
        g_follow = true;
    }
    Row& r = rows[size_t(g_row)];
    if (pressed & kLeft) {
        if (r.change) r.change(-1);
        else g_in_list = false;  // a key or a button: left goes back to the categories
    }
    if ((pressed & kRight) && r.change) r.change(+1);
    if (pressed & kAccept) {
        if (r.activate) r.activate();
        else if (r.change) r.change(+1);
    }
}

// ---- the mouse ----

// what the page and the quit question drew where, for the pointer (render thread, under g_lock)
enum HitKind { kHitCat, kHitRow, kHitLess, kHitMore, kHitBar, kHitToggle, kHitThumb, kHitTrack, kHitYes, kHitNo };
struct Hit {
    ImVec2 a, b;
    HitKind kind;
    int index = 0;
    float t0 = 0, t1 = 0;  // a slider's track ends
    bool Contains(float x, float y) const { return x >= a.x && x < b.x && y >= a.y && y < b.y; }
};
std::vector<Hit> g_hits;
int g_hover_cat = -1;  // the category under the pointer, -1 none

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
            kGrey = Rgba(150, 146, 136), kInk = Rgba(40, 32, 22), kCream = Rgba(226, 216, 194),
            kMuted = Rgba(176, 166, 146);

// a colour at a share of its alpha
ImU32 Fade(ImU32 c, float k) {
    uint32_t a = (c >> IM_COL32_A_SHIFT) & 0xFF;
    return (c & ~IM_COL32_A_MASK) | (uint32_t(std::lround(a * std::clamp(k, 0.0f, 1.0f))) << IM_COL32_A_SHIFT);
}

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

// ---- the panel's art ----
// resources\menu\panel.png, decoded once and scaled (Fant) on a worker thread to the size it is drawn at, given to
// the renderer as UI image kPanelImage. Until it is there, or without it, the page draws a plain panel instead

constexpr float kPanelW = 2400, kPanelH = 1600;  // the art's size: the units of everything on the page
constexpr float kPanelHeight = 0.74f;            // of the window's height (at most 92% of its width)
// the art's zones (left, top, right, bottom)
constexpr float kCatZone[4] = {40, 210, 573, 1220};     // the categories
constexpr float kListZone[4] = {602, 192, 2369, 1348};  // the options
constexpr float kDescZone[4] = {608, 1376, 2364, 1563}; // the focused option's description
constexpr float kVerZone[4] = {107, 60, 494, 161};      // the version
constexpr int kPanelImage = 0;

struct Art {
    std::mutex m;                  // px, w, h: the worker's
    std::vector<uint8_t> px;       // the PNG as BGRA
    uint32_t w = 0, h = 0;
    std::atomic<bool> busy{false};
    std::atomic<bool> missing{false};  // no file or unreadable: plain panel
    uint32_t asked_w = 0, asked_h = 0; // the size last sent for (render thread)
} g_art;

fs::path ResourceDir() {
    std::error_code ec;
    fs::path p = app::ExeDir();
    for (int i = 0; i <= 5 && !p.empty(); i++, p = p.parent_path()) {
        if (fs::is_directory(p / "resources", ec)) return p / "resources";
        if (p == p.parent_path()) break;
    }
    return {};
}

// WIC: a source as BGRA at w x h (scaled with the Fant filter when it differs); empty on a failure
std::vector<uint8_t> Pixels(IWICImagingFactory* wic, IWICBitmapSource* src, uint32_t w, uint32_t h) {
    UINT sw = 0, sh = 0;
    if (FAILED(src->GetSize(&sw, &sh)) || !sw || !sh) return {};
    ComPtr<IWICBitmapSource> from = src;
    if (sw != w || sh != h) {
        ComPtr<IWICBitmapScaler> scaler;
        if (FAILED(wic->CreateBitmapScaler(&scaler)) ||
            FAILED(scaler->Initialize(src, w, h, WICBitmapInterpolationModeFant)))
            return {};
        from = scaler;
    }
    ComPtr<IWICFormatConverter> conv;
    if (FAILED(wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(from.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                WICBitmapPaletteTypeCustom)))
        return {};
    std::vector<uint8_t> px(size_t(w) * h * 4);
    if (FAILED(conv->CopyPixels(nullptr, w * 4, UINT(px.size()), px.data()))) return {};
    return px;
}

// worker thread: the art at w x h to the renderer
void MakeArt(uint32_t w, uint32_t h) {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<IWICImagingFactory> wic;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic)))) {
        g_art.missing = true;
        return;
    }
    std::lock_guard lock(g_art.m);
    if (g_art.px.empty()) {
        fs::path file = ResourceDir() / "menu" / "panel.png";
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        UINT fw = 0, fh = 0;
        if (ResourceDir().empty() ||
            FAILED(wic->CreateDecoderFromFilename(file.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                                                  &decoder)) ||
            FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&fw, &fh)) || !fw || !fh) {
            LOGR("pc menu: no panel art (%s), a plain panel instead", file.string().c_str());
            g_art.missing = true;
            return;
        }
        g_art.px = Pixels(wic.Get(), frame.Get(), fw, fh);
        g_art.w = fw;
        g_art.h = fh;
        if (g_art.px.empty()) {
            LOGR("pc menu: %s could not be read, a plain panel instead", file.string().c_str());
            g_art.missing = true;
            return;
        }
        LOGR("pc menu: panel art %ux%u", fw, fh);
    }
    std::vector<uint8_t> px;
    if (w == g_art.w && h == g_art.h) {
        px = g_art.px;
    } else {
        ComPtr<IWICBitmap> bmp;
        if (SUCCEEDED(wic->CreateBitmapFromMemory(g_art.w, g_art.h, GUID_WICPixelFormat32bppBGRA, g_art.w * 4,
                                                  UINT(g_art.px.size()), g_art.px.data(), &bmp)))
            px = Pixels(wic.Get(), bmp.Get(), w, h);
    }
    if (!px.empty()) app::SetUiImage(kPanelImage, std::move(px), w, h);
}

// render thread: the art at the size the panel is drawn at, asked for again when that changes
void* PanelArt(uint32_t w, uint32_t h) {
    if (g_art.missing) return nullptr;
    if ((w != g_art.asked_w || h != g_art.asked_h) && w && h && !g_art.busy.exchange(true)) {
        g_art.asked_w = w;
        g_art.asked_h = h;
        std::thread([w, h] {
            MakeArt(w, h);
            g_art.busy = false;
        }).detach();
    }
    return app::UiImage(kPanelImage);
}

// the panel in the window: panel units to pixels
struct Panel {
    float s = 1;  // pixels a unit
    ImVec2 o;     // the top left
    ImVec2 P(float x, float y) const { return {o.x + x * s, o.y + y * s}; }
    float operator()(float v) const { return v * s; }
};

Panel PanelLayout() {
    ImVec2 d = ImGui::GetIO().DisplaySize;
    Panel p;
    p.s = std::min(d.y * kPanelHeight / kPanelH, d.x * 0.92f / kPanelW);
    float w = std::round(kPanelW * p.s), h = std::round(kPanelH * p.s);
    p.s = h / kPanelH;
    p.o = {std::floor((d.x - w) / 2), std::floor((d.y - h) / 2)};
    return p;
}

// the options' layout, in panel units
constexpr float kRowH = 86, kHeaderH = 104;
constexpr float kListPad = 18;   // above the first row and below the last
constexpr float kRowLeft = 26;   // the rows' left, from the zone's
constexpr float kRowRight = 64;  // their right, from the zone's: the scroll bar is in it
constexpr float kChildIndent = 64;
constexpr float kControlW = 620; // the controls' column, at the rows' right
constexpr float kLabelSize = 42, kValueSize = 40;

float RowHeight(const Row& r) { return r.kind == Kind::Header ? kHeaderH : kRowH; }

std::map<int, float> g_switch;  // each switch's knob, 0 off to 1 on, eased (key: category * 1000 + row)
float g_scroll_max = 0;         // the drawn list's: most scroll, in units
float g_track[2] = {0, 0};      // the scroll bar's track in the window, top and bottom
float g_thumb_h = 0;            //   and its thumb's height
float g_grab = 0;               // a dragged thumb: the pointer below its top

void DrawPanel(ImDrawList* dl, const Panel& p) {
    ImVec2 a = p.P(0, 0), b = p.P(kPanelW, kPanelH);
    if (void* art = PanelArt(uint32_t(std::lround(kPanelW * p.s)), uint32_t(std::lround(kPanelH * p.s)))) {
        dl->AddImage(art, a, b);
        return;
    }
    // no art: the same zones, plainly
    dl->AddRectFilled(a, b, Rgba(14, 12, 10, 250));
    auto zone = [&](const float* z, float grow) {
        dl->AddRectFilled(p.P(z[0] - grow, z[1] - grow), p.P(z[2] + grow, z[3] + grow), Rgba(62, 50, 38, 250));
    };
    float cats[4] = {kCatZone[0], kVerZone[1] - 10, kCatZone[2], kPanelH - 30};
    zone(cats, 0);
    float title[4] = {kListZone[0], 30, kListZone[2], kListZone[1] - 24};
    zone(title, 0);
    zone(kListZone, 0);
    zone(kDescZone, 0);
    TextC(dl, p(84), p.P((title[0] + title[2]) / 2, (title[1] + title[3]) / 2), Rgba(20, 16, 12), "PC OPTIONS");
}

void DrawCategories(ImDrawList* dl, const Panel& p) {
    const float* z = kCatZone;
    float pulse = 0.7f + 0.3f * std::sin(float(ImGui::GetTime()) * 4.0f);
    for (int i = 0; i < kCategoryCount; i++) {
        float y0 = z[1] + 30 + i * 128.0f, y1 = y0 + 108;
        ImVec2 a = p.P(z[0] + 16, y0), b = p.P(z[2] - 16, y1);
        bool sel = i == g_cat, hover = i == g_hover_cat;
        if (sel) {
            dl->AddRectFilledMultiColor(a, b, Rgba(206, 170, 96, 90), Rgba(206, 170, 96, 14), Rgba(206, 170, 96, 14),
                                        Rgba(206, 170, 96, 90));
            dl->AddRectFilled(a, {a.x + p(10), b.y}, kGold);
            if (!g_in_list) dl->AddRect(a, b, Fade(kGold, pulse), p(6), 0, p(3));
        } else if (hover) {
            dl->AddRectFilled(a, b, Rgba(206, 170, 96, 34));
        }
        float size = p(58);
        ImVec2 ts = TextSize(size, kCategories[i]);
        Text(dl, size, {a.x + p(44), (a.y + b.y - ts.y) / 2}, sel ? kWhite : hover ? kCream : kMuted, kCategories[i]);
        g_hits.push_back({a, b, kHitCat, i});
    }
}

// a switch centred on c; t: its knob, 0 off to 1 on
void DrawSwitch(ImDrawList* dl, const Panel& p, ImVec2 c, float t, bool focus, float alpha) {
    float w = p(118), h = p(52), r = h / 2;
    ImVec2 a{c.x - w / 2, c.y - h / 2}, b{c.x + w / 2, c.y + h / 2};
    ImU32 off = Rgba(30, 25, 20), on = kGold;
    auto mix = [](ImU32 x, ImU32 y, float k) {
        ImVec4 u = ImGui::ColorConvertU32ToFloat4(x), v = ImGui::ColorConvertU32ToFloat4(y);
        return ImGui::ColorConvertFloat4ToU32({u.x + (v.x - u.x) * k, u.y + (v.y - u.y) * k, u.z + (v.z - u.z) * k,
                                               u.w + (v.w - u.w) * k});
    };
    dl->AddRectFilled(a, b, Fade(mix(off, on, t), alpha), r);
    dl->AddRect(a, b, Fade(focus ? kCream : kGoldDim, alpha), r, 0, p(3));
    float kx = a.x + r + (w - 2 * r) * t;
    dl->AddCircleFilled({kx, c.y + p(2)}, r - p(7), Fade(Rgba(0, 0, 0, 90), alpha));  // shadow
    dl->AddCircleFilled({kx, c.y}, r - p(8), Fade(focus ? kWhite : kCream, alpha));
    const char* text = t > 0.5f ? "On" : "Off";
    ImVec2 ts = TextSize(p(kValueSize), text);
    Text(dl, p(kValueSize), {b.x + p(22), c.y - ts.y / 2}, Fade(focus ? kWhite : kMuted, alpha), text);
}

void DrawList(ImDrawList* dl, const Panel& p, const std::vector<Row>& rows) {
    const float* z = kListZone;
    float view = (z[3] - z[1]) - 2 * kListPad;  // the rows' visible height
    float total = 0;
    for (const Row& r : rows) total += RowHeight(r);
    g_scroll_max = std::max(total - view, 0.0f);
    // the focused row into view, with a header right above it
    if (g_follow && g_in_list && g_row >= 0 && g_row < int(rows.size())) {
        float top = 0;
        for (int i = 0; i < g_row; i++) top += RowHeight(rows[size_t(i)]);
        float bottom = top + RowHeight(rows[size_t(g_row)]);
        if (g_row > 0 && rows[size_t(g_row - 1)].kind == Kind::Header) top -= kHeaderH;
        if (top < g_scroll) g_scroll = top;
        if (bottom > g_scroll + view) g_scroll = bottom - view;
    }
    g_follow = false;
    g_scroll = std::clamp(g_scroll, 0.0f, g_scroll_max);
    float k = std::min(1.0f, ImGui::GetIO().DeltaTime * 16.0f);
    g_shown += (g_scroll - g_shown) * k;
    if (std::abs(g_scroll - g_shown) < 0.5f) g_shown = g_scroll;

    float clip0 = z[1] + 6, clip1 = z[3] - 6;
    dl->PushClipRect(p.P(z[0], clip0), p.P(z[2], clip1), true);
    float x0 = z[0] + kRowLeft, x1 = z[2] - kRowRight;
    float cx1 = x1 - 24, cx0 = cx1 - kControlW;  // the controls' column
    float y = z[1] + kListPad - g_shown;
    float pulse = 0.75f + 0.25f * std::sin(float(ImGui::GetTime()) * 5.0f);
    for (int i = 0; i < int(rows.size()); i++) {
        const Row& r = rows[size_t(i)];
        float h = RowHeight(r), y0 = y, y1 = y + h - 6;
        y += h;
        if (y1 < clip0 || y0 > clip1) continue;
        float cy = (y0 + y1) / 2;
        ImVec2 a = p.P(x0, y0), b = p.P(x1, y1);
        // hits only where the row shows
        ImVec2 ha{a.x, std::max(a.y, p.P(0, clip0).y)}, hb{b.x, std::min(b.y, p.P(0, clip1).y)};
        if (r.kind == Kind::Header) {
            float size = p(40);
            ImVec2 ts = TextSize(size, r.label.c_str());
            ImVec2 at = p.P(x0 + 20, y1 - 24);
            Text(dl, size, {at.x, at.y - ts.y}, kGold, r.label.c_str());
            dl->AddRectFilled(p.P(x0 + 20, y1 - 14), p.P(x1, y1 - 10), kGoldDim);
            continue;
        }
        bool focus = g_in_list && i == g_row;
        float alpha = r.active && !r.active() ? 0.42f : 1.0f;
        if (focus) {
            dl->AddRectFilledMultiColor(a, b, Rgba(206, 170, 96, 74), Rgba(206, 170, 96, 16), Rgba(206, 170, 96, 16),
                                        Rgba(206, 170, 96, 74));
            dl->AddRectFilled(a, {a.x + p(8), b.y}, kGold);
        }
        g_hits.push_back({ha, hb, kHitRow, i});
        // the label, a child's indented under a corner line
        float lx = x0 + 34;
        if (r.child) {
            float gx = lx + 14;
            dl->AddRectFilled(p.P(gx, y0 - 2), p.P(gx + 3, cy), Fade(kGoldDim, alpha));
            dl->AddRectFilled(p.P(gx, cy - 1.5f), p.P(gx + 32, cy + 1.5f), Fade(kGoldDim, alpha));
            lx += kChildIndent;
        }
        float size = p(kLabelSize);
        ImVec2 ls = TextSize(size, r.label.c_str());
        ImVec2 lc = p.P(lx, cy);
        Text(dl, size, {lc.x, lc.y - ls.y / 2}, Fade(focus ? kWhite : kCream, alpha), r.label.c_str());

        float vsize = p(kValueSize);
        ImVec2 c0 = p.P(cx0, cy), c1 = p.P(cx1, cy), cc = p.P((cx0 + cx1) / 2, cy);
        switch (r.kind) {
            case Kind::Toggle: {
                bool on = r.on();
                float& t = g_switch.try_emplace(g_cat * 1000 + i, on ? 1.0f : 0.0f).first->second;
                t += ((on ? 1.0f : 0.0f) - t) * std::min(1.0f, ImGui::GetIO().DeltaTime * 18.0f);
                if (std::abs(t - (on ? 1.0f : 0.0f)) < 0.01f) t = on ? 1.0f : 0.0f;
                ImVec2 sc{cc.x - p(40), cc.y};
                DrawSwitch(dl, p, sc, t, focus, alpha);
                g_hits.push_back({{sc.x - p(80), ha.y}, {sc.x + p(150), hb.y}, kHitToggle, i});
                break;
            }
            case Kind::Slider: {
                float t0 = cx0 + 24, t1 = cx1 - 150;
                float f = std::clamp(r.fill(), 0.0f, 1.0f);
                ImVec2 ta = p.P(t0, cy - 6), tb = p.P(t1, cy + 6);
                dl->AddRectFilled(ta, tb, Fade(Rgba(24, 20, 16), alpha), p(6));
                ImVec2 fb = p.P(t0 + (t1 - t0) * f, cy + 6);
                dl->AddRectFilled(ta, fb, Fade(focus ? kGold : kGoldDim, alpha), p(6));
                ImVec2 kc = p.P(t0 + (t1 - t0) * f, cy);
                bool held = g_drag == kDragSlider && focus;
                dl->AddCircleFilled({kc.x, kc.y + p(2)}, p(20), Fade(Rgba(0, 0, 0, 90), alpha));
                dl->AddCircleFilled(kc, p(held ? 22 : 19), Fade(focus ? kWhite : kCream, alpha));
                if (focus) dl->AddCircle(kc, p(held ? 22 : 19), kGold, 0, p(3));
                std::string v = r.value();
                ImVec2 vs = TextSize(vsize, v.c_str());
                Text(dl, vsize, {c1.x - vs.x, c1.y - vs.y / 2}, Fade(focus ? kWhite : kMuted, alpha),
                     v.c_str());
                Hit hit{{p.P(t0 - 30, 0).x, ha.y}, {p.P(t1 + 30, 0).x, hb.y}, kHitBar, i};
                hit.t0 = p.P(t0, 0).x;
                hit.t1 = p.P(t1, 0).x;
                g_hits.push_back(hit);
                break;
            }
            case Kind::Choice: {
                std::string v = r.value();
                ImU32 ac = Fade(focus ? kGold : kGoldDim, alpha);
                Arrow(dl, p.P(cx0 + 30, cy), p(15), -1, ac);
                Arrow(dl, p.P(cx1 - 30, cy), p(15), 1, ac);
                TextC(dl, vsize, cc, Fade(focus ? kWhite : kMuted, alpha), v.c_str());
                g_hits.push_back({{c0.x, ha.y}, {p.P(cx0 + 90, 0).x, hb.y}, kHitLess, i});
                g_hits.push_back({{p.P(cx1 - 90, 0).x, ha.y}, {c1.x, hb.y}, kHitMore, i});
                break;
            }
            case Kind::Key: {
                std::string v = r.value();
                bool capturing = g_capture == r.action;
                ImVec2 vs = TextSize(vsize, v.c_str());
                ImVec2 ka{cc.x - std::max(vs.x / 2 + p(26), p(120)), cc.y - p(30)};
                ImVec2 kb{cc.x + std::max(vs.x / 2 + p(26), p(120)), cc.y + p(30)};
                dl->AddRectFilled(ka, kb, Rgba(24, 20, 16, capturing ? 230 : 160), p(8));
                dl->AddRect(ka, kb, capturing ? Fade(kGold, pulse) : focus ? kCream : kGoldDim, p(8), 0, p(3));
                TextC(dl, vsize, cc, capturing ? kGold : focus ? kWhite : kMuted, v.c_str());
                break;
            }
            case Kind::Button: {
                const char* t = "Reset";
                ImVec2 ka{cc.x - p(120), cc.y - p(30)}, kb{cc.x + p(120), cc.y + p(30)};
                dl->AddRectFilled(ka, kb, focus ? Rgba(206, 170, 96, 70) : Rgba(24, 20, 16, 160), p(8));
                dl->AddRect(ka, kb, focus ? kGold : kGoldDim, p(8), 0, p(3));
                TextC(dl, vsize, cc, focus ? kWhite : kMuted, t);
                break;
            }
            default:
                break;
        }
    }
    dl->PopClipRect();

    // the scroll bar, when the list is longer than its zone
    g_thumb_h = 0;
    if (g_scroll_max > 0) {
        float bx0 = z[2] - 40, bx1 = z[2] - 20, by0 = z[1] + kListPad, by1 = z[3] - kListPad;
        ImVec2 ta = p.P(bx0, by0), tb = p.P(bx1, by1);
        dl->AddRectFilled(ta, tb, Rgba(24, 20, 16, 200), p(10));
        float th = std::max((tb.y - ta.y) * view / total, p(70));
        float ty = ta.y + (tb.y - ta.y - th) * (g_shown / g_scroll_max);
        bool held = g_drag == kDragThumb;
        dl->AddRectFilled({ta.x, ty}, {tb.x, ty + th}, held ? kGold : Rgba(206, 170, 96, 170), p(10));
        g_track[0] = ta.y;
        g_track[1] = tb.y;
        g_thumb_h = th;
        g_hits.push_back({{ta.x - p(10), ta.y}, {tb.x + p(10), tb.y}, kHitTrack});
        g_hits.push_back({{ta.x - p(10), ty}, {tb.x + p(10), ty + th}, kHitThumb});
    }
}

void DrawPage(ImDrawList* dl) {
    std::vector<Row> rows = Rows(g_cat);
    g_hits.clear();
    Panel p = PanelLayout();
    DrawPanel(dl, p);

    // the version
    {
        const float* z = kVerZone;
        std::string v = "v" MOHF_VERSION;
        TextC(dl, p(60), p.P((z[0] + z[2]) / 2, (z[1] + z[3]) / 2), kMuted, v.c_str());
    }
    DrawCategories(dl, p);
    DrawList(dl, p, rows);

    // Experimental: the per-level tuning (lamps, atmosphere) isn't done for every level yet
    if (g_cat == 5) {
        const float* z = kListZone;
        float size = p(110);
        ImVec2 c = p.P((z[0] + z[2]) / 2, z[3] - kListPad - 70);
        TextC(dl, size, {c.x + p(4), c.y + p(4)}, Rgba(0, 0, 0, 180), "UNFINISHED");
        TextC(dl, size, c, Rgba(220, 30, 30, 255), "UNFINISHED");
    }

    // the description: the focused option's, or the category's
    const float* z = kDescZone;
    std::string help;
    if (g_in_list && g_row >= 0 && g_row < int(rows.size())) help = rows[size_t(g_row)].help;
    else help = std::string(kCategoryHelp[g_cat]) + kSaved;
    dl->AddText(g_font ? g_font : ImGui::GetFont(), p(38), p.P(z[0] + 30, z[1] + 22), kCream, help.c_str(), nullptr,
                p(z[2] - z[0] - 60));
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

// the left button is down now (for drags; clicks come as messages)
bool LeftHeld() {
    HWND hwnd = static_cast<HWND>(app::Window());
    if (!hwnd || GetForegroundWindow() != hwnd) return false;
    return (GetAsyncKeyState(GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON) & 0x8000) != 0;
}

float g_drag_t0 = 0, g_drag_t1 = 1;  // a dragged slider's track ends in the window
float g_drag_x = 0;                  //   and where the pointer set it last
int g_drag_row = -1;

// the dragged scroll bar thumb's top at y
void ThumbTo(float y) {
    float room = g_track[1] - g_track[0] - g_thumb_h;
    if (room <= 0) return;
    g_scroll = g_shown = std::clamp((y - g_grab - g_track[0]) / room, 0.0f, 1.0f) * g_scroll_max;
}

// the pointer on the page and the quit question (render thread, under g_lock, after drawing): hovering focuses an
// option or lights a category, a left click picks a category, changes an option (arrows, a switch, Enter's action
// on the row), and held on a slider or the scroll bar drags it; a right click closes, the wheel scrolls
void Mouse() {
    float x = 0, y = 0;
    bool have = menumouse::Pointer(x, y);
    bool moved = menumouse::Moved();
    int left = menumouse::TakeLeftClicks(), right = menumouse::TakeRightClicks(), wheel = menumouse::TakeWheel();
    if (g_capture >= 0) {  // a key is being bound: the buttons are keys then (Message)
        g_drag = kDragNone;
        return;
    }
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
    std::vector<Row> rows = Rows(g_cat);

    // a drag goes on while the button is held, wherever the pointer is
    if (g_drag != kDragNone) {
        if (!LeftHeld()) {
            g_drag = kDragNone;
        } else if (have && g_drag == kDragSlider && x != g_drag_x) {
            g_drag_x = x;
            if (g_drag_row >= 0 && g_drag_row < int(rows.size()) && rows[size_t(g_drag_row)].fill)
                SetFill(rows[size_t(g_drag_row)], (x - g_drag_t0) / std::max(g_drag_t1 - g_drag_t0, 1.0f));
        } else if (have && g_drag == kDragThumb) {
            ThumbTo(y);
        }
        if (g_drag != kDragNone) return;
    }

    g_hover_cat = hit && hit->kind == kHitCat ? hit->index : -1;
    bool on_row = hit && hit->kind >= kHitRow && hit->kind <= kHitToggle && hit->index < int(rows.size());
    if (on_row && moved) {
        g_in_list = true;
        g_row = hit->index;
    }
    if (left && hit) {
        const Row* r = on_row ? &rows[size_t(hit->index)] : nullptr;
        if (r) {
            g_in_list = true;
            g_row = hit->index;
        }
        switch (hit->kind) {
            case kHitCat:
                if (hit->index != g_cat) SetCategory(hit->index);
                g_in_list = false;
                break;
            case kHitLess:
            case kHitMore:
                if (r && r->change) r->change(hit->kind == kHitLess ? -1 : 1);
                break;
            case kHitBar:
                if (r && r->fill && r->change) {
                    SetFill(*r, (x - hit->t0) / std::max(hit->t1 - hit->t0, 1.0f));
                    g_drag = kDragSlider;
                    g_drag_row = hit->index;
                    g_drag_x = x;
                    g_drag_t0 = hit->t0;
                    g_drag_t1 = hit->t1;
                }
                break;
            case kHitToggle:
            case kHitRow:
                if (r && r->activate) r->activate();
                else if (r && r->change) r->change(+1);
                break;
            case kHitThumb:
                g_drag = kDragThumb;
                g_grab = y - hit->a.y;
                break;
            case kHitTrack: {  // a page up or down, toward the pointer
                float page = (kListZone[3] - kListZone[1]) - 2 * kListPad - kRowH;
                float room = g_track[1] - g_track[0] - g_thumb_h;
                float top = g_track[0] + (g_scroll_max > 0 ? room * g_shown / g_scroll_max : 0);
                g_scroll += y < top ? -page : page;
                break;
            }
            default:
                break;
        }
    }
    if (right) {
        Close();
        return;
    }
    if (wheel) g_scroll -= wheel * kRowH * 1.5f;  // DrawList keeps it in range
}

}  // namespace

void SaveSoon() {
    g_save_soon = true;
}

void Ui() {
    std::lock_guard guard(g_lock);
    if (!kernel::g_base) return;
    if (g_save_soon.exchange(false)) {
        if (g_open) g_changed = true;  // written when the page closes
        else SaveAll();
    }
    Frame f = GameFrame();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    {
        // the panel's art made at the window's size before the page opens, so it is there at once
        Panel p = PanelLayout();
        PanelArt(uint32_t(std::lround(kPanelW * p.s)), uint32_t(std::lround(kPanelH * p.s)));
    }
    if (g_quit) DrawQuit(dl, f);
    else if (g_open) DrawPage(dl);
    else if (g_on_options) DrawEntry(dl, f, g_selected);
    if (g_quit || g_open) Mouse();
}

uint32_t ScreenObject() { return g_screen; }
bool Overlay() { return g_open || g_quit; }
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
    Reset();
}

void OpenPagePaused() {
    std::lock_guard guard(g_lock);
    if (menumouse::PauseIndex() < 0) return;
    Reset();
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
                Reset();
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
            Reset();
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
