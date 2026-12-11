// The mouse in the game's menus (docs/menu_mouse.md). The front end and the pause screen run on EA's UI studio (UIS):
// each IStudio turns the controller's buttons into studio events every frame (0x51690) and the screen's scripts move
// the highlight. Here, after that input step, the pointer is hit-tested against the current screen's boxes (kBoxes,
// marked out by hand with the dev build's box editor) and the studio is sent the same events a controller would
// (UISProcessEvent, 0x4F0B0): browse events until the hovered box's option is the highlighted one, select (7) on a
// click, back (6, 9) on a right click. A box is live only while its option can be chosen; a screen without boxes
// takes only right click and the wheel.
#include "menu_mouse.h"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <iterator>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include <imgui.h>

#include "app/app.h"
#include "core/log.h"
#include "kernel/kernel.h"
#include "pc_menu.h"
#include "widescreen.h"

namespace menumouse {

namespace {

using Clock = std::chrono::steady_clock;
int64_t Now() { return Clock::now().time_since_epoch().count(); }
double Seconds(int64_t ticks) { return double(ticks) * Clock::period::num / Clock::period::den; }
int64_t Ticks(double seconds) { return int64_t(seconds * Clock::period::den / Clock::period::num); }

// ---- the window's side: clicks, the wheel, the keyboard ----

std::atomic<int> g_left{0}, g_right{0}, g_wheel{0};  // wheel in 120ths of a notch
std::atomic<int64_t> g_key_time{0};    // last key press: the pointer hides until the mouse moves
std::atomic<int64_t> g_mouse_time{1};  // last mouse move or click
std::atomic<int64_t> g_menu_time{0};   // last frame a menu studio took input
std::atomic<int64_t> g_shell_time{0};  // last frame the front end's studio took input
constexpr double kMenuSeconds = 0.2;   // the pointer stays this long after the last such frame

HWND Hwnd() { return static_cast<HWND>(app::Window()); }

// the cursor in the window's client area, and that area's size; false when the window is not in front or the cursor
// is outside it
bool Cursor(float& x, float& y, float& w, float& h) {
    HWND hwnd = Hwnd();
    if (!hwnd || GetForegroundWindow() != hwnd) return false;
    POINT p;
    RECT r;
    if (!GetCursorPos(&p) || !ScreenToClient(hwnd, &p) || !GetClientRect(hwnd, &r)) return false;
    if (r.right <= 0 || r.bottom <= 0 || p.x < 0 || p.y < 0 || p.x >= r.right || p.y >= r.bottom) return false;
    x = float(p.x);
    y = float(p.y);
    w = float(r.right);
    h = float(r.bottom);
    return true;
}

bool MenuUp() { return pcmenu::Overlay() || Seconds(Now() - g_menu_time) < kMenuSeconds; }
bool KeyboardHidden() { return g_key_time.load() > g_mouse_time.load(); }

// each time the pointer shows again after it was hidden (no menu, or a key pressed), the cursor starts at the
// window's centre. g_warps counts those moves, so the pointer trackers do not take them for the user's.
std::atomic<bool> g_recentre{true};
std::atomic<int> g_warps{0};
void Recentre() {
    if (!MenuUp() || KeyboardHidden()) {
        g_recentre = true;
        return;
    }
    HWND hwnd = Hwnd();
    RECT r;
    if (!g_recentre.load() || !hwnd || GetForegroundWindow() != hwnd || !GetClientRect(hwnd, &r) || r.right <= 0 ||
        r.bottom <= 0)
        return;  // tried again once the window is in front
    if (!g_recentre.exchange(false)) return;
    POINT c{r.right / 2, r.bottom / 2};
    ClientToScreen(hwnd, &c);
    SetCursorPos(c.x, c.y);
    g_warps++;
}

// the game's 4:3 picture in a window of this size, as the renderer shows it (on a wide frame the middle 4:3, where its
// menus and text are drawn)
using Frame = widescreen::Rect;
Frame FrameIn(float w, float h) { return widescreen::Picture(w, h); }

// ---- the guest ----

constexpr uint32_t kShellStudio = 0x2FA430 + 0x18F4;  // CShellMenu's IStudio
constexpr uint32_t kPauseStudio = 0x2FA370 + 0x70;    // the pause screen's IStudio
constexpr uint32_t kPaused = 0x2FA370 + 0x6C;         // byte: the game is paused (0x70B70)
constexpr uint32_t kLockedPort = 0x1479DC;            // the port that paused the game, -1 for any
constexpr uint32_t kProcessEvent = 0x4F0B0;           // UISProcessEvent(info, port + 1, button, count, values, all)
constexpr uint32_t kMeasure = 0x9A820;                // jmp 0x9A4C0 (font data, text, &x, &y, &w, &h)
constexpr uint32_t kPrint = 0x45AC0;                  // thiscall, ecx = the font: (float x, float y, char* text)
constexpr uint32_t kUisMagic = 0x5549535F;            // 'UIS_'
// UIS info: +0x24 current screen, +0x2C screen count, +0x30 screens (12 bytes: +0 group, +2 id, +8 data),
// +0x50 modal count, +0x54 modals (40 bytes: +0x24 id, +0x26 group)
// the studio's buttons (0x51690): Start and A 7, Back 1, d-pad 2 up 3 down 4 left 5 right, B 6 and 9
constexpr int kUp = 2, kDown = 3, kLeft = 4, kRight = 5, kSelect = 7, kBack = 6, kBack2 = 9;

// The readable regions VirtualQuery found, kept until the next studio input (ForgetRegions): the pointer reads
// thousands of guest values a frame, and a system call for each cost the pause screen frames. Game thread only.
struct Region {
    uint32_t from, to;  // guest addresses, to exclusive
};
Region g_regions[32];
uint32_t g_region_count = 0, g_region_next = 0;
void ForgetRegions() { g_region_count = g_region_next = 0; }

bool Committed(uint32_t va) {
    for (uint32_t i = 0; i < g_region_count; i++)
        if (va >= g_regions[i].from && va < g_regions[i].to) return true;
    MEMORY_BASIC_INFORMATION mi;
    if (VirtualQuery(kernel::g_base + va, &mi, sizeof(mi)) != sizeof(mi) || mi.State != MEM_COMMIT ||
        (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
        return false;
    int64_t base = static_cast<uint8_t*>(mi.BaseAddress) - kernel::g_base;  // may start below the guest's 4 GB
    uint64_t from = uint64_t(std::max<int64_t>(base, 0));
    uint64_t to = std::min<uint64_t>(uint64_t(std::max<int64_t>(base + int64_t(mi.RegionSize), 0)), 0xFFFFFFFFull);
    if (to <= from) return true;
    g_regions[g_region_next] = {uint32_t(from), uint32_t(to)};
    g_region_next = (g_region_next + 1) % std::size(g_regions);
    g_region_count = std::min<uint32_t>(g_region_count + 1, std::size(g_regions));
    return true;
}
bool Readable(uint32_t va, uint32_t size = 4) {
    if (!kernel::g_base || va < 0x10000 || va + size < va) return false;
    return Committed(va) && ((va & ~0xFFFu) == ((va + size - 1) & ~0xFFFu) || Committed(va + size - 1));
}
uint32_t R32(uint32_t va) { return Readable(va) ? kernel::R32(va) : 0; }
float RF(uint32_t va) {
    uint32_t u = R32(va);
    float f;
    std::memcpy(&f, &u, 4);
    return std::isfinite(f) ? f : 0.0f;
}
// a pointer the screen's loader may have left as an offset into its block
uint32_t Ptr(uint32_t block, uint32_t v) { return v && v < 0x200000 ? block + v : v; }

struct Rect {
    float x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool Valid() const { return std::isfinite(x0) && std::isfinite(y1) && x1 > x0 && y1 > y0; }
    bool Contains(float x, float y) const { return x >= x0 && x < x1 && y >= y0 && y < y1; }
    float Area() const { return (x1 - x0) * (y1 - y0); }
    float Cx() const { return (x0 + x1) / 2; }
    float Cy() const { return (y0 + y1) / 2; }
};

// the shell's 640 x 448 space to the guest's picture (0..1), through the screen object's title-safe rectangle
// (0x9AA50: +0x58 width, +0x5C height, +0x8C..+0x98 the rectangle), as pc_menu.cpp places its box
constexpr float kShellW = 640.0f, kShellH = 448.0f;
struct Space {
    float left = 0, top = 0, sx = 1, sy = 1;  // shell to picture
    float w = 640, h = 480;                   // the guest's screen pixels
};
Space ReadSpace() {
    Space s;
    uint32_t screen = pcmenu::ScreenObject();
    if (!screen || !Readable(screen + 0x58, 0x44)) return s;
    float w = float(kernel::R32(screen + 0x58)), h = float(kernel::R32(screen + 0x5C));
    if (w <= 0 || h <= 0) return s;
    s.w = w;
    s.h = h;
    s.left = float(int32_t(kernel::R32(screen + 0x8C))) / w;
    s.top = float(int32_t(kernel::R32(screen + 0x90))) / h;
    s.sx = float(int32_t(kernel::R32(screen + 0x94)) - int32_t(kernel::R32(screen + 0x8C))) / w;
    s.sy = float(int32_t(kernel::R32(screen + 0x98)) - int32_t(kernel::R32(screen + 0x90))) / h;
    return s;
}
Rect ShellToUnit(const Space& s, const Rect& r) {
    return {s.left + r.x0 / kShellW * s.sx, s.top + r.y0 / kShellH * s.sy, s.left + r.x1 / kShellW * s.sx,
            s.top + r.y1 / kShellH * s.sy};
}

std::vector<uint32_t> g_drawing;  // the control states the studio is drawing (Transform), game thread

// ---- a screen's items ----

// the pause screen (pausescr.scr in each level.viv): its choices are coloured, not enabled, so they are listed here.
// A list counts while its control is enabled; its index is an int in that control's state.
struct Choices {
    int control;
    uint32_t index;          // offset in the control's state
    std::vector<int> items;  // by index
    int back;                // the index a right click selects, -1: the screen's own back
};
struct Known {
    uint32_t controls, maps, objects;
    std::vector<Choices> lists;  // the first enabled one counts
};
const Known kKnown[] = {
    // the "Abort Mission?" box (C5: 0 C7, 1 C6), then the page (C1: 0 CONTINUE C2, 1 QUIT C3)
    {16, 21, 2, {{5, 0x70, {7, 6}, -1}, {1, 0x74, {2, 3}, 0}}},
};

// the pause page's OPTIONS, added between CONTINUE and QUIT (docs/pc_menu.md): it opens the PC options page. The page's
// list is C1 (+0x74 the index: 0 CONTINUE C2, 1 QUIT C3), shown while C1 is enabled and the abort question (C5) is not.
// The script paints the highlighted text red (230, 60, 60) and the other grey (100, 100, 100), through the text
// records at each item's state +0x74 (colour as floats at +0x14..+0x20), and pulses the highlighted one's alpha
// (state +0x48, UIS rate action 0x24). While OPTIONS is highlighted the font print hook prints both grey (the game's
// state is left alone: its index stays where it was and its pulse runs on, unseen).
constexpr int kPauseOptions = -3;  // OPTIONS' item number
constexpr int kPauseList = 1, kPauseContinue = 2, kPauseQuit = 3, kPauseAbort = 5;
constexpr uint32_t kPauseIndex = 0x74, kPausePainted = 0x78;
std::atomic<bool> g_pause_options{false};  // OPTIONS is highlighted
std::atomic<int> g_pause_index{-1};        // the page's index (0 CONTINUE, 1 QUIT), -1 while the page is not up
std::atomic<int> g_pause_request{0};       // from the keyboard (pcmenu::Pad): a PauseMove, 0 none
int64_t g_pause_since = 0;                 // when OPTIONS was highlighted: its pulse
uint32_t g_pause_states[4] = {};           // C0..C3's states while the page is up, else 0
std::atomic<int64_t> g_pause_time{0};      // the pause studio's last input with the page up
constexpr double kPauseSeconds = 0.2;      // the page counts as up this long after
bool PauseFresh() { return Seconds(Now() - g_pause_time) < kPauseSeconds; }
// CONTINUE as the font printed it this frame, in the guest's screen pixels: OPTIONS is printed beside it
struct Printed {
    bool valid = false;
    float x = 0, y = 0;     // where it was printed
    float mx = 0, my = 0;   // the measure's offset
    float w = 0, h = 0;
};
Printed g_continue_text;
bool g_printing_options = false;

constexpr uint32_t Sig(uint32_t controls, uint32_t maps, uint32_t objects) {
    return controls | maps << 12 | objects << 24;
}
// the screens with boxes, by signature (control, map and object counts; the scripts are in shell.viv's .SCR files,
// the pause screen's in each level's archive)
constexpr uint32_t kMainSig = Sig(37, 31, 2);         // Master_Main
constexpr uint32_t kLogSig = Sig(243, 142, 2);        // MissionLog
constexpr uint32_t kOptionsSig = Sig(23, 14, 2);      // Options_Main
constexpr uint32_t kBonusSig = Sig(41, 33, 2);        // opt_SecretCodes
constexpr uint32_t kControllerSig = Sig(26, 14, 2);   // Controller_Main
constexpr uint32_t kAudioSig = Sig(19, 14, 2);        // opt_Audio_Main
constexpr uint32_t kDifficultySig = Sig(20, 41, 2);   // opt_Difficulty
constexpr uint32_t kRecordsSig = Sig(15, 14, 2);      // PersonalRecords_Main
constexpr uint32_t kMedalsSig = Sig(33, 31, 2);       // PR_Medals
constexpr uint32_t kReturnSig = Sig(36, 56, 2);       // SaveContinueReplay
constexpr uint32_t kPauseSig = Sig(16, 21, 2);        // PauseScr
constexpr uint32_t kSubtitlesSig = Sig(4, 11, 2);     // Subtitle

// the Options screen (pc_menu.cpp): its Controller box, and the PC box added beside it
constexpr int kControllerItem = 5;
constexpr int kPcBox = -2;  // the PC box's item number
// the main menu: Back there asks to quit (pc_menu.cpp) unless its own dialog (control 29) is up
constexpr int kMainDialog = 29;
// the main menu (master_main): C0 +0x74 is the index, Left/Right step it (wrapping over 6: C1 Options, C17
// multiplayer, C4 Play, C13 the pistol's place (next mission), C7 records, C10 Gallery; C13 is skipped while it is
// inactive)
constexpr int kMainIndex = 0x74;
constexpr int kMainPistol = 13;
constexpr int kMainMultiplayer = 1;  // the figurines' index
constexpr int kMainPistolIndex = 3;  // the pistol's index (next mission)
// the mission log (missionlog): C0 +0x74 the page (0 the missions or a mission's levels, 1 the game list), which
// Left/Right switch. C2 the mission list: +0x78 the mission, +0x7C 1 while the missions show (0: a mission's
// levels), +0x88 the missions' available flags (7). C3, C32, ... the missions' level lists: +0xA0 the row,
// +0x8C the rows' flags (5). C217 the game list (save, load, new, delete): +0x74 the index. Up/Down step them.
// C222 the yes/no question (new game, ...), enabled while it is up: +0x70 0 yes (C227), 1 no (C228), Left/Right.
constexpr int kLogRoot = 0, kLogMissions = 2, kLogGames = 217, kLogQuestion = 222;
constexpr int kLogLevels[7] = {3, 32, 61, 90, 119, 148, 187};

// The boxes, made with the dev build's box editor (menu_boxes.toml beside the dev exe), in the shell's 640 x 448
// space. Each is tied to its option's place in the screen script's own state:
// - kMainItem, kMission, kLevel, kSave, and the index kinds (kLogAnswer to kReturnAnswer): an index in a control's
//   state (IndexOf). Hovering sends the browse events one after another in the same frame until the index is the
//   box's (the scripts' handlers run at once, so the steps between never show).
// - kItem: a control the screen highlights by its enable flag (or the pause page's lists, the PC box, the pause
//   page's OPTIONS), browsed to with the learned moves (NextButton).
enum Kind {
    kMainItem,       // a: index
    kMission,        // a: mission
    kLevel,          // a: mission, b: row
    kSave,           // a: index (save, load, new, delete)
    kLogAnswer,      // a: 0 yes, 1 no
    kBonus,          // a: index (C0 +0xD8, Up/Down, wraps over 10, skips the codes not unlocked)
    kControllerOpt,  // a: index (C0 +0x78, Left/Right: 0 controls C1, 1 invert C5, 2 crosshairs C8, 3 grenade C11,
                     // 4 vibration C14)
    kAudioOpt,       // a: index (C0 +0x78, Left/Right: 0 effects C1, 1 music C4)
    kMedal,          // a: index (C0 +0x78, all four), b: a second index for the same place, -1 none
    kReturn,         // a: index (C0 +0x7C, Up/Down: 0 save C18, 1 continue C17 (skipped while C0 +0x80 is 0),
                     // 2 replay C16, 3 return to the menu C15); while C0 +0x8C is 0
    kReturnAnswer,   // a: index (C0 +0x94, Up/Down: 0 yes C2, 1 no C1); while C0 +0x8C is not 0
    kItem,           // a: control, kPcBox or kPauseOptions
    kToggle,         // the screen's only option: select flips it (Subtitle: C0 +0x74 on/off)
};
struct UserBox {
    const char* name;  // as in menu_boxes.toml
    uint32_t sig;
    Kind kind;
    int a, b;
    float x0, y0, x1, y1;
};
const UserBox kBoxes[] = {
    // the main menu
    {"mainmenu_options", kMainSig, kMainItem, 0, 0, 0.50f, 159.00f, 97.50f, 257.00f},
    {"mainmenu_play", kMainSig, kMainItem, 2, 0, 185.67f, 159.74f, 375.67f, 264.74f},
    {"mainmenu_nextmission", kMainSig, kMainItem, 3, 0, 378.67f, 127.78f, 478.67f, 197.78f},
    {"mainmenu_records", kMainSig, kMainItem, 4, 0, 374.67f, 13.84f, 598.67f, 123.84f},
    {"mainmenu_gallery", kMainSig, kMainItem, 5, 0, 537.00f, 138.50f, 639.00f, 279.50f},
    // the mission log
    {"mission_dday", kLogSig, kMission, 0, 0, 108.50f, 99.19f, 208.50f, 126.19f},
    {"mission_storminport", kLogSig, kMission, 1, 0, 108.50f, 137.81f, 304.50f, 166.81f},
    {"mission_needlehaystack", kLogSig, kMission, 2, 0, 109.75f, 175.89f, 313.75f, 207.89f},
    {"mission_bridges", kLogSig, kMission, 3, 0, 111.25f, 215.14f, 342.25f, 248.14f},
    {"mission_rollingthunder", kLogSig, kMission, 4, 0, 110.00f, 255.91f, 278.00f, 287.91f},
    {"mission_horton", kLogSig, kMission, 5, 0, 111.75f, 296.48f, 293.75f, 327.48f},
    {"mission_savegame", kLogSig, kSave, 0, 0, 385.75f, 330.54f, 504.75f, 347.54f},
    {"mission_loadgame", kLogSig, kSave, 1, 0, 387.25f, 350.77f, 509.25f, 367.77f},
    {"mission_newgame", kLogSig, kSave, 2, 0, 386.75f, 370.61f, 498.75f, 387.61f},
    {"mission_deletegame", kLogSig, kSave, 3, 0, 386.25f, 390.66f, 530.25f, 407.66f},
    // a mission's levels, by row (missions 2 to 6 start with their briefing; D-Day has none)
    {"level_M1L1", kLogSig, kLevel, 0, 0, 157.25f, 140.68f, 307.25f, 169.68f},
    {"level_M1L2", kLogSig, kLevel, 0, 1, 158.75f, 181.43f, 288.75f, 210.43f},
    {"level_M2_briefing", kLogSig, kLevel, 1, 0, 155.00f, 142.36f, 232.00f, 172.36f},
    {"level_M2L1", kLogSig, kLevel, 1, 1, 159.50f, 180.19f, 303.50f, 211.19f},
    {"level_M2L2", kLogSig, kLevel, 1, 2, 159.00f, 220.44f, 271.00f, 252.44f},
    {"level_M2L3", kLogSig, kLevel, 1, 3, 160.00f, 260.77f, 301.00f, 291.77f},
    {"level_M2L4", kLogSig, kLevel, 1, 4, 159.75f, 301.46f, 312.75f, 330.46f},
    {"level_M3_briefing", kLogSig, kLevel, 2, 0, 157.00f, 144.48f, 230.00f, 171.48f},
    {"level_M3L1", kLogSig, kLevel, 2, 1, 158.75f, 181.31f, 288.75f, 211.31f},
    {"level_M3L2", kLogSig, kLevel, 2, 2, 158.75f, 220.63f, 304.75f, 249.63f},
    {"level_M3L3", kLogSig, kLevel, 2, 3, 159.75f, 260.96f, 327.75f, 290.96f},
    {"level_M4_briefing", kLogSig, kLevel, 3, 0, 156.75f, 143.36f, 230.75f, 171.36f},
    {"level_M4L1", kLogSig, kLevel, 3, 1, 159.75f, 181.31f, 299.75f, 211.31f},
    {"level_M4L2", kLogSig, kLevel, 3, 2, 159.50f, 221.82f, 268.50f, 249.82f},
    {"level_M4L3", kLogSig, kLevel, 3, 3, 159.00f, 261.39f, 299.00f, 290.39f},
    {"level_M5_briefing", kLogSig, kLevel, 4, 0, 156.50f, 142.73f, 230.50f, 170.73f},
    {"level_M5L1", kLogSig, kLevel, 4, 1, 157.25f, 180.38f, 241.25f, 210.38f},
    {"level_M5L2", kLogSig, kLevel, 4, 2, 159.25f, 222.82f, 333.25f, 248.82f},
    {"level_M5L3", kLogSig, kLevel, 4, 3, 158.75f, 261.20f, 234.75f, 289.20f},
    {"level_M6_briefing", kLogSig, kLevel, 5, 0, 156.00f, 141.73f, 231.00f, 171.73f},
    {"level_M6L1", kLogSig, kLevel, 5, 1, 161.00f, 182.12f, 335.00f, 209.12f},
    {"level_M6L2", kLogSig, kLevel, 5, 2, 160.00f, 222.57f, 266.00f, 249.57f},
    {"level_M6L3", kLogSig, kLevel, 5, 3, 159.50f, 260.70f, 295.50f, 291.70f},
    {"level_M6L4", kLogSig, kLevel, 5, 4, 160.00f, 301.40f, 305.00f, 329.40f},
    // the mission log's yes/no question
    {"newgame_yes", kLogSig, kLogAnswer, 0, 0, 164.00f, 262.00f, 254.00f, 322.00f},
    {"newgame_no", kLogSig, kLogAnswer, 1, 0, 319.67f, 263.38f, 409.67f, 323.38f},
    // Options (the passwords box holds the bonus box: the smaller one wins where they overlap)
    {"options_passwords", kOptionsSig, kItem, 1, 0, 16.67f, 171.13f, 156.67f, 373.13f},
    {"options_bonus", kOptionsSig, kItem, 3, 0, 83.50f, 321.47f, 144.50f, 369.47f},
    {"options_controller", kOptionsSig, kItem, 5, 0, 167.33f, 274.38f, 297.33f, 344.38f},
    {"options_pcmenu", kOptionsSig, kItem, kPcBox, 0, 182.83f, 205.32f, 279.83f, 266.32f},
    {"options_audio", kOptionsSig, kItem, 7, 0, 286.83f, 218.94f, 445.83f, 277.94f},
    {"options_subtitles", kOptionsSig, kItem, 11, 0, 435.00f, 278.29f, 575.00f, 348.29f},
    {"options_difficulty", kOptionsSig, kItem, 9, 0, 388.83f, 349.24f, 523.83f, 413.24f},
    // Options > Subtitles
    {"subtitles_toggle", kSubtitlesSig, kToggle, 0, 0, 178.00f, 240.80f, 468.00f, 390.80f},
    // Options > Bonus (the codes in the list's order)
    {"bonus_torpedo", kBonusSig, kBonus, 0, 0, 88.00f, 92.27f, 260.00f, 122.27f},
    {"bonus_silverbullet", kBonusSig, kBonus, 1, 0, 87.50f, 123.63f, 198.50f, 152.63f},
    {"bonus_bulletshield", kBonusSig, kBonus, 2, 0, 86.83f, 153.87f, 203.83f, 183.87f},
    {"bonus_perfectionist", kBonusSig, kBonus, 3, 0, 87.50f, 185.29f, 204.50f, 215.29f},
    {"bonus_invisenemy", kBonusSig, kBonus, 4, 0, 85.00f, 216.71f, 237.00f, 246.71f},
    {"bonus_achilleshead", kBonusSig, kBonus, 5, 0, 87.17f, 247.77f, 216.17f, 276.77f},
    {"bonus_rubbernades", kBonusSig, kBonus, 6, 0, 86.50f, 278.13f, 249.50f, 306.13f},
    {"bonus_menwithhats", kBonusSig, kBonus, 7, 0, 85.33f, 308.56f, 231.33f, 338.56f},
    {"bonus_snipeorama", kBonusSig, kBonus, 8, 0, 84.00f, 340.72f, 220.00f, 369.72f},
    // Options > Controller
    {"controller_controls", kControllerSig, kControllerOpt, 0, 0, 69.67f, 132.90f, 289.67f, 285.90f},
    {"controller_invertaxis", kControllerSig, kControllerOpt, 1, 0, 340.83f, 203.21f, 449.83f, 236.21f},
    {"controller_crosshairs", kControllerSig, kControllerOpt, 2, 0, 476.17f, 203.14f, 589.17f, 236.14f},
    {"controller_nadecook", kControllerSig, kControllerOpt, 3, 0, 408.83f, 305.07f, 517.83f, 337.07f},
    {"controller_vibrate", kControllerSig, kControllerOpt, 4, 0, 387.17f, 344.24f, 540.17f, 384.24f},
    // Options > Audio
    {"audio_soundeffects", kAudioSig, kAudioOpt, 0, 0, 120.00f, 98.07f, 208.00f, 182.07f},
    {"audio_music", kAudioSig, kAudioOpt, 1, 0, 444.83f, 99.49f, 529.83f, 185.49f},
    // Options > Difficulty
    {"difficulty_easy", kDifficultySig, kItem, 7, 0, 129.67f, 58.24f, 489.67f, 138.24f},
    {"difficulty_normal", kDifficultySig, kItem, 4, 0, 138.00f, 167.24f, 478.00f, 247.24f},
    {"difficulty_hard", kDifficultySig, kItem, 1, 0, 108.33f, 276.31f, 508.33f, 356.31f},
    // Personal records
    {"records_medals", kRecordsSig, kItem, 2, 0, 156.00f, 224.09f, 476.00f, 364.09f},
    {"records_stats", kRecordsSig, kItem, 4, 0, 227.67f, 53.69f, 477.67f, 213.69f},
    // Personal records > Medals (index: 0 C1, 1 C2, 2 and 7 C9 (the middle), 3 C3, 4 C4, 5 C5, 6 C6, 8 C7, 9 C8)
    {"medals_1", kMedalsSig, kMedal, 0, -1, 48.67f, 22.89f, 138.67f, 162.89f},
    {"medals_2", kMedalsSig, kMedal, 1, -1, 168.00f, 23.40f, 258.00f, 163.40f},
    {"medals_3", kMedalsSig, kMedal, 2, 7, 278.33f, 87.29f, 368.33f, 227.29f},
    {"medals_4", kMedalsSig, kMedal, 3, -1, 383.33f, 24.89f, 473.33f, 164.89f},
    {"medals_5", kMedalsSig, kMedal, 4, -1, 499.33f, 24.71f, 589.33f, 164.71f},
    {"medals_6", kMedalsSig, kMedal, 5, -1, 50.00f, 173.29f, 140.00f, 313.29f},
    {"medals_7", kMedalsSig, kMedal, 6, -1, 167.33f, 173.98f, 257.33f, 313.98f},
    {"medals_8", kMedalsSig, kMedal, 8, -1, 383.67f, 175.09f, 473.67f, 315.09f},
    {"medals_9", kMedalsSig, kMedal, 9, -1, 498.67f, 174.93f, 588.67f, 314.93f},
    // the pause screen: the page, then the abort question
    {"pausescreen_continue", kPauseSig, kItem, kPauseContinue, 0, 38.00f, 359.84f, 162.00f, 379.84f},
    {"pausescreen_options", kPauseSig, kItem, kPauseOptions, 0, 258.67f, 359.34f, 370.67f, 380.34f},
    {"pausescreen_quit", kPauseSig, kItem, kPauseQuit, 0, 500.67f, 360.91f, 560.67f, 382.91f},
    {"pausequit_no", kPauseSig, kItem, 6, 0, 368.33f, 241.50f, 410.33f, 264.50f},
    {"pausequit_yes", kPauseSig, kItem, 7, 0, 227.00f, 243.56f, 273.00f, 265.56f},
    // after a level: save / continue / replay / return to the menu, then the continue-without-saving question
    {"returnscreen_save", kReturnSig, kReturn, 0, 0, 235.67f, 169.30f, 285.67f, 198.30f},
    {"returnscreen_continue", kReturnSig, kReturn, 1, 0, 235.33f, 210.74f, 329.33f, 237.74f},
    {"returnscreen_replay", kReturnSig, kReturn, 2, 0, 239.00f, 249.07f, 359.00f, 279.07f},
    {"returnscreen_returntomenu", kReturnSig, kReturn, 3, 0, 235.67f, 290.82f, 437.67f, 316.82f},
    {"continuewithoutsave_yes", kReturnSig, kReturnAnswer, 0, 0, 300.67f, 235.76f, 350.67f, 265.76f},
    {"continuewithoutsave_no", kReturnSig, kReturnAnswer, 1, 0, 303.00f, 277.76f, 343.00f, 307.76f},
};

struct Screen {
    uint32_t data = 0;
    uint32_t sig = 0;  // control, map and object counts
    uint32_t count = 0;
    std::vector<uint32_t> states;  // by control
    std::vector<int> parent;       // by control, -1 for none
    std::vector<int> items;        // the controls the pointer can highlight
    uint32_t buttons = 0;          // the browse buttons any control takes (bit per button)
    const Known* known = nullptr;
    bool options = false, main = false, log = false;
};

// UIS byte code (the decomp's UISStack.c): each opcode's operand bytes
int OperandBytes(uint8_t op) {
    switch (op) {
        case 2: case 0x71: case 69: case 81: case 0x70: case 88: return 1;
        case 15: case 16: case 17: case 67: case 78: case 99: case 100: case 101: return 4;
        case 85: case 0x6B: case 86: case 87: case 95: case 96: case 104: case 0x6E: return 6;
        case 89: return 7;
    }
    return 0;
}
constexpr uint8_t kPush = 16, kPush2 = 15, kCall = 67, kRet = 68, kStore = 86, kAddress = 87;

struct Op {
    uint8_t op;
    int32_t a;  // first operand: an immediate or offset
    int16_t b;  // stack slot of the 6-byte forms
};

// a function's code to its first return
std::vector<Op> Decode(uint32_t pc) {
    std::vector<Op> out;
    for (int n = 0; n < 4096 && Readable(pc, 8); n++) {
        uint8_t op = kernel::G<uint8_t>(pc);
        Op o{op, 0, 0};
        int size = OperandBytes(op);
        if (size >= 4) o.a = int32_t(kernel::R32(pc + 1));
        if (size == 6 || size == 7) o.b = int16_t(kernel::R16(pc + 5));
        out.push_back(o);
        pc += 1 + size;
        if (op == kRet) break;
    }
    return out;
}

// the function sets the enable flag of the control it is given (push 1; store at +4 of slot -3): a highlight
bool SetsEnable(uint32_t pc) {
    std::vector<Op> code = Decode(pc);
    for (size_t i = 1; i < code.size(); i++)
        if (code[i].op == kStore && code[i].a == 4 && code[i].b == -3 &&
            (code[i - 1].op == kPush || code[i - 1].op == kPush2) && code[i - 1].a == 1)
            return true;
    return false;
}

std::map<uint32_t, Screen> g_screens;  // by data address

const Screen& Analyse(uint32_t data) {
    Screen& s = g_screens[data];
    uint32_t count = R32(data), maps = R32(data + 8), objects = R32(data + 0x18);
    uint32_t sig = Sig(count, maps, objects);
    if (s.data == data && s.sig == sig) return s;
    s = Screen{};
    s.data = data;
    s.sig = sig;
    if (count == 0 || count > 1024) return s;
    s.count = count;
    uint32_t controls = Ptr(data, R32(data + 4));
    s.states.resize(count);
    s.parent.assign(count, -1);
    std::vector<bool> item(count, false);
    struct Handler {
        int control;
        uint32_t pc;
    };
    std::vector<Handler> work;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t entry = controls + i * 20;
        s.states[i] = Ptr(data, R32(entry));
        uint32_t map_count = R32(entry + 4), map_list = Ptr(data, R32(entry + 8));
        for (uint32_t m = 0; m < map_count && m < 256; m++) {
            uint32_t map = Ptr(data, R32(map_list + m * 4));
            uint32_t actions = R32(map + 4), list = Ptr(data, R32(map + 8));
            for (uint32_t a = 0; a < actions && a < 256; a++) {
                uint32_t action = list + a * 8;
                if (!Readable(action, 8) || kernel::R16(action) != 0xFFFF) continue;
                uint32_t child = kernel::R32(action + 4);
                if (child < count && s.parent[child] < 0 && child != i) s.parent[child] = int(i);
            }
        }
        uint32_t events = R32(entry + 0xC), list = Ptr(data, R32(entry + 0x10));
        for (uint32_t e = 0; e < events && e < 256; e++) {
            uint32_t event = list + e * 8;
            if (!Readable(event, 8)) break;
            uint16_t flags = kernel::R16(event), id = kernel::R16(event + 2);
            if (id == 0xFFFF || !(flags & 0xC000)) continue;
            if (flags & 0x8000) {
                if ((id == kSelect || id == 0) && i != 0) item[i] = true;  // takes select itself
                if (id >= kUp && id <= kRight) s.buttons |= 1u << id;
            }
            work.push_back({int(i), Ptr(data, kernel::R32(event + 4))});
        }
    }
    // the controls a handler highlights: "lea OFF, slot; call F" where F sets its argument's enable flag, OFF from the
    // handler's own control
    std::map<uint32_t, int> state_index;
    for (uint32_t i = 0; i < count; i++) state_index[s.states[i]] = int(i);
    std::map<uint32_t, bool> sets_enable;
    std::set<std::pair<int, uint32_t>> seen;
    while (!work.empty() && seen.size() < 4096) {
        Handler h = work.back();
        work.pop_back();
        if (!seen.insert({h.control, h.pc}).second) continue;
        std::vector<Op> code = Decode(h.pc);
        for (size_t j = 0; j < code.size(); j++) {
            if (code[j].op != kCall) continue;
            uint32_t target = data + uint32_t(code[j].a);
            work.push_back({h.control, target});
            for (size_t back = 1; back <= 3 && back <= j; back++) {
                if (code[j - back].op != kAddress) continue;
                auto known = sets_enable.find(target);
                bool sets = known != sets_enable.end() ? known->second : (sets_enable[target] = SetsEnable(target));
                auto it = state_index.find(s.states[size_t(h.control)] + uint32_t(code[j - back].a));
                if (sets && it != state_index.end() && it->second != 0) item[size_t(it->second)] = true;
                break;
            }
        }
    }
    s.options = sig == kOptionsSig;
    s.main = sig == kMainSig;
    s.log = sig == kLogSig;
    for (const Known& k : kKnown) {
        if (sig != Sig(k.controls, k.maps, k.objects)) continue;
        s.known = &k;
        std::fill(item.begin(), item.end(), false);
        for (const Choices& c : k.lists)
            for (int i : c.items)
                if (i < int(count)) item[size_t(i)] = true;
    }
    // the innermost only: a page or a box holding items is not one itself
    std::vector<bool> holds(count, false);
    for (uint32_t i = 0; i < count; i++) {
        if (!item[i]) continue;
        for (int p = s.parent[i], guard = 0; p >= 0 && guard < 64; p = s.parent[size_t(p)], guard++) holds[size_t(p)] = true;
    }
    for (uint32_t i = 0; i < count; i++)
        if (item[i] && !holds[i]) s.items.push_back(int(i));
    LOGR("menu mouse: screen %08X, %u controls, %u maps, %u objects: %zu items", data, count, maps, objects,
         s.items.size());
    return s;
}

// an item and where it is, in the picture (0..1)
struct Item {
    int control;
    std::vector<Rect> rects;
    Rect Bounds() const {
        Rect b{1e9f, 1e9f, -1e9f, -1e9f};
        for (const Rect& r : rects) {
            b.x0 = std::min(b.x0, r.x0);
            b.y0 = std::min(b.y0, r.y0);
            b.x1 = std::max(b.x1, r.x1);
            b.y1 = std::max(b.y1, r.y1);
        }
        return b;
    }
};

// the item under a point of the picture: of those whose rectangle holds it, the smallest rectangle
int HitTest(const std::vector<Item>& items, float u, float v) {
    int best = -1;
    float area = 1e9f;
    for (size_t i = 0; i < items.size(); i++)
        for (const Rect& r : items[i].rects)
            if (r.Contains(u, v) && r.Area() < area) {
                area = r.Area();
                best = int(i);
            }
    return best;
}

bool Enabled(uint32_t state) { return Readable(state, 8) && kernel::R32(state + 4) == 1; }

// the highlighted item (its control, kPcBox, or -1 when none or more than one)
int Current(const Screen& s, const Choices** list) {
    *list = nullptr;
    if (s.known) {
        for (const Choices& c : s.known->lists) {
            if (c.control >= int(s.count) || !Enabled(s.states[size_t(c.control)])) continue;
            *list = &c;
            if (c.control == kPauseList && g_pause_options) return kPauseOptions;
            int32_t index = int32_t(R32(s.states[size_t(c.control)] + c.index));
            return index >= 0 && index < int(c.items.size()) ? c.items[size_t(index)] : -1;
        }
        return -1;
    }
    if (s.options && pcmenu::BoxSelected()) return kPcBox;
    int found = -1;
    for (int c : s.items) {
        if (!Enabled(s.states[size_t(c)])) continue;
        if (found >= 0) return -1;
        found = c;
    }
    return found;
}

// ---- browsing to an item ----

struct EdgeKey {
    uint32_t sig;
    int from, button;
    bool operator<(const EdgeKey& o) const {
        return std::tie(sig, from, button) < std::tie(o.sig, o.from, o.button);
    }
};
std::map<EdgeKey, int> g_edges;  // a browse button from an item led to this item
std::map<EdgeKey, int> g_fails;  // it led nowhere this many times
constexpr int kDeadAfter = 3;
constexpr int kWaitFrames = 30;  // for a browse event to show; scripts ignore input while they animate
constexpr int kMaxSteps = 30;

struct Nav {
    uint32_t data = 0;
    int target = -1;  // control, kPcBox, or -1
    bool select = false;
    int from = -1, button = -1, wait = 0, steps = 0;
    int64_t started = 0;
} g_nav;

int Toward(int from_control, int to_control, const std::vector<Item>& items, int button_order[4]) {
    // the direction from one item to the other, best first
    const Item *a = nullptr, *b = nullptr;
    for (const Item& i : items) {
        if (i.control == from_control) a = &i;
        if (i.control == to_control) b = &i;
    }
    float dx = 0, dy = 0;
    if (a && b && !a->rects.empty() && !b->rects.empty()) {
        dx = b->Bounds().Cx() - a->Bounds().Cx();
        dy = b->Bounds().Cy() - a->Bounds().Cy();
    }
    int h = dx >= 0 ? kRight : kLeft, v = dy >= 0 ? kDown : kUp;
    int h2 = h == kRight ? kLeft : kRight, v2 = v == kDown ? kUp : kDown;
    if (std::abs(dx) >= std::abs(dy)) {
        int o[4] = {h, v, v2, h2};
        std::memcpy(button_order, o, sizeof(o));
    } else {
        int o[4] = {v, h, h2, v2};
        std::memcpy(button_order, o, sizeof(o));
    }
    return 4;
}

// the next browse button from the highlighted item towards the target: along known moves, else an untried button
// at the nearest item that has one; -1 when there is no way
int NextButton(const Screen& s, int from, int target, const std::vector<Item>& items) {
    std::vector<int> buttons;
    for (int b = kUp; b <= kRight; b++)
        if (s.buttons & (1u << b)) buttons.push_back(b);
    if (buttons.empty()) buttons = {kUp, kDown, kLeft, kRight};
    // breadth first over the known moves
    std::map<int, std::pair<int, int>> via;  // item -> (previous item, button)
    std::deque<int> queue{from};
    via[from] = {from, -1};
    int explore_at = -1;
    while (!queue.empty()) {
        int at = queue.front();
        queue.pop_front();
        if (at == target) break;
        bool untried = false;
        for (int b : buttons) {
            EdgeKey k{s.sig, at, b};
            auto e = g_edges.find(k);
            if (e != g_edges.end()) {
                if (!via.count(e->second)) {
                    via[e->second] = {at, b};
                    queue.push_back(e->second);
                }
            } else if (g_fails[k] < kDeadAfter) {
                untried = true;
            }
        }
        if (untried && explore_at < 0) explore_at = at;
    }
    int goal = via.count(target) ? target : explore_at;
    if (goal < 0) return -1;
    if (goal == from) {
        if (goal == target) return -1;
        int order[4];
        Toward(from, target, items, order);
        for (int b : order)
            if (std::find(buttons.begin(), buttons.end(), b) != buttons.end() && !g_edges.count({s.sig, from, b}) &&
                g_fails[{s.sig, from, b}] < kDeadAfter)
                return b;
        return -1;
    }
    int at = goal, button = -1;
    while (at != from) {
        button = via[at].second;
        at = via[at].first;
    }
    return button;
}

void Send(X86Context& ctx, uint32_t info, int port, int button) {
    uint32_t saved = ctx.esp;
    ctx.esp = (ctx.esp - 0x20) & ~0xFu;
    uint32_t value = ctx.esp;
    kernel::W32(value, 0x3F800000);  // 1.0, a full press
    ctx.esp -= 0x10;
    kernel::CallGuest(ctx, kProcessEvent, {info, uint32_t(port + 1), uint32_t(button), 1, value, 0});
    ctx.esp = saved;
}

// Sounds started by the steps of one move (StepTo). A menu's sounds start through 0x7F780 (one argument: a request
// record; +0 type, +4 sound); while a step is sent they are held back, and only those of the last step are played, so
// a hover sounds like the item it lands on and nothing in between. Game thread only.
constexpr uint32_t kSoundStart = 0x7F780;
constexpr uint32_t kSoundRecord = 0x40;  // what is kept of a request (the largest seen is 0x2C)
bool g_hold_sounds = false;
std::vector<std::array<uint8_t, kSoundRecord>> g_held;

void SendHeld(X86Context& ctx, uint32_t info, int port, int button) {
    g_held.clear();
    g_hold_sounds = true;
    Send(ctx, info, port, button);
    g_hold_sounds = false;
}

void PlayHeld(X86Context& ctx) {
    auto held = std::move(g_held);
    g_held.clear();
    for (const auto& record : held) {
        uint32_t saved = ctx.esp;
        ctx.esp = (ctx.esp - kSoundRecord - 0x10) & ~0xFu;
        uint32_t at = ctx.esp;
        std::memcpy(kernel::HostPtr(at), record.data(), kSoundRecord);
        ctx.esp -= 0x10;
        kernel::CallGuest(ctx, kSoundStart, {at});
        ctx.esp = saved;
    }
}

}  // namespace

bool SoundStart(uint32_t record) {
    if (!g_hold_sounds) return false;
    if (g_held.size() < 8) {
        std::array<uint8_t, kSoundRecord> copy{};
        std::memcpy(copy.data(), kernel::HostPtr(record), kSoundRecord);
        g_held.push_back(copy);
    }
    return true;
}

namespace {

// ---- the pointer as the game thread sees it ----

struct Track {
    float x = -1, y = -1;
    int warps = 0;
    bool Moved(float nx, float ny) {
        if (int w = g_warps.load(); w != warps) {  // recentred: where it is now is not a move
            warps = w;
            x = nx;
            y = ny;
            return false;
        }
        bool moved = std::abs(nx - x) + std::abs(ny - y) >= 2.0f;
        if (moved) {
            x = nx;
            y = ny;
        }
        return moved;
    }
};
Track g_game_track, g_ui_track;

// the hit boxes for the dev build's view
std::mutex g_boxes_lock;
struct Box {
    Rect r;
    int kind;  // 0 item, 1 highlighted, 2 under the pointer, 3 the target
};
std::vector<Box> g_boxes;
ScreenInfo g_info;  // for the dev build's box editor, under g_boxes_lock

}  // namespace

// ---- window thread ----

void Message(uint32_t msg, uintptr_t wp, intptr_t lp, bool captured) {
    static LPARAM last_move = -1;
    switch (msg) {
        case WM_MOUSEMOVE:
            if (lp != last_move) {
                last_move = lp;
                g_mouse_time = Now();
            }
            break;
        case WM_LBUTTONDOWN:
            g_mouse_time = Now();
            if (captured) g_left++;  // the click that captures the cursor is not a menu click
            break;
        case WM_RBUTTONDOWN:
            g_mouse_time = Now();
            g_right++;
            break;
        case WM_MOUSEWHEEL:
            g_mouse_time = Now();
            g_wheel += GET_WHEEL_DELTA_WPARAM(wp);
            break;
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN:
            if (!(lp & (1 << 30))) g_key_time = Now();
            break;
    }
}

bool Active() { return MenuUp(); }
bool FrontEnd() { return Seconds(Now() - g_shell_time) < kMenuSeconds; }

bool Pointer(float& x, float& y) {
    float w, h;
    Recentre();
    if (!MenuUp() || KeyboardHidden() || !Cursor(x, y, w, h)) return false;
    ImVec2 d = ImGui::GetIO().DisplaySize;  // the client area, in the renderer's units
    x *= d.x / w;
    y *= d.y / h;
    return true;
}

bool Moved() {
    float x, y;
    return Pointer(x, y) && g_ui_track.Moved(x, y);
}

int TakeLeftClicks() { return g_left.exchange(0); }
int TakeRightClicks() { return g_right.exchange(0); }
int TakeWheel() {
    int w = g_wheel.load();
    int notches = w / 120;
    g_wheel -= notches * 120;
    return notches;
}

// ---- render thread ----

void Ui() {
    float x, y;
    bool shown = Pointer(x, y);
    // a line in the log each time the pointer shows or hides, and why
    static int told = -1;
    float cx, cy, cw, ch;
    int why = shown ? 0 : !MenuUp() ? 1 : KeyboardHidden() ? 2 : GetForegroundWindow() != Hwnd() ? 3 : !Cursor(cx, cy, cw, ch) ? 4 : 5;
    if (why != told) {
        static const char* kWhy[] = {"shown", "hidden: no menu", "hidden: a key was pressed", "hidden: the window is not in front",
                                     "hidden: the cursor is outside the window", "hidden"};
        LOGR("menu mouse: pointer %s", kWhy[why]);
        told = why;
    }
    if (!shown) return;
    ImVec2 d = ImGui::GetIO().DisplaySize;
    Frame f = FrameIn(d.x, d.y);
    float s = std::max(f.h / 30.0f, 14.0f) / 20.0f;  // a 20-unit arrow, 24 pixels at 720
    auto P = [&](float px, float py) { return ImVec2(x + px * s, y + py * s); };
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImU32 fill = IM_COL32(246, 240, 226, 255), edge = IM_COL32(20, 16, 10, 255);
    // filled as convex parts: the head's two halves and the tail
    dl->AddTriangleFilled(P(0, 0), P(0, 17), P(4.2f, 13.2f), fill);
    dl->AddTriangleFilled(P(0, 0), P(4.2f, 13.2f), P(12, 12), fill);
    ImVec2 tail[4] = {P(3.6f, 12.4f), P(7, 19.6f), P(9.6f, 18.4f), P(6.4f, 11.6f)};
    dl->AddConvexPolyFilled(tail, 4, fill);
    ImVec2 outline[7] = {P(0, 0), P(0, 17), P(4.2f, 13.2f), P(7, 19.6f), P(9.6f, 18.4f), P(6.8f, 12.2f), P(12, 12)};
    dl->AddPolyline(outline, 7, edge, ImDrawFlags_Closed, std::max(1.0f, 1.2f * s));
}

ScreenInfo CurrentScreen() {
    std::lock_guard guard(g_boxes_lock);
    ScreenInfo info = g_info;
    info.valid = info.valid && Seconds(Now() - g_menu_time) < kMenuSeconds;
    return info;
}

void PictureRect(float& x, float& y, float& w, float& h) {
    ImVec2 d = ImGui::GetIO().DisplaySize;
    Frame f = FrameIn(d.x, d.y);
    x = f.x;
    y = f.y;
    w = f.w;
    h = f.h;
}

void DrawHitBoxes() {
    std::vector<Box> boxes;
    {
        std::lock_guard guard(g_boxes_lock);
        boxes = g_boxes;
    }
    if (!MenuUp()) return;
    ImVec2 d = ImGui::GetIO().DisplaySize;
    Frame f = FrameIn(d.x, d.y);
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImU32 colours[4] = {IM_COL32(80, 200, 255, 200), IM_COL32(120, 255, 120, 230), IM_COL32(255, 220, 80, 255),
                              IM_COL32(255, 90, 90, 255)};
    for (const Box& b : boxes)
        dl->AddRect({f.x + b.r.x0 * f.w, f.y + b.r.y0 * f.h}, {f.x + b.r.x1 * f.w, f.y + b.r.y1 * f.h},
                    colours[b.kind & 3], 0, 0, b.kind ? 2.0f : 1.0f);
}

// ---- game thread ----

void Transform(uint32_t action, uint32_t transform) {
    if (action == 1) g_drawing.push_back(transform - 8);
    else if (action == 2 && !g_drawing.empty()) g_drawing.pop_back();
}

namespace {

// a string's size in a font, with the game's measure: the offset from the print position and the size, in pixels
bool Measure(X86Context& ctx, uint32_t font, uint32_t text, Printed& m) {
    if (!Readable(font + 0x24) || !Readable(text)) return false;
    uint32_t data = kernel::R32(font + 0x24);
    if (!Readable(data)) return false;
    uint32_t saved = ctx.esp;
    ctx.esp = (ctx.esp - 0x40) & ~0xFu;
    uint32_t out = ctx.esp;
    for (uint32_t i = 0; i < 4; i++) kernel::W32(out + i * 4, 0);
    ctx.esp -= 0x10;
    kernel::CallGuest(ctx, kMeasure, {data, text, out, out + 4, out + 8, out + 12});
    ctx.esp = saved;
    m.mx = RF(out);
    m.my = RF(out + 4);
    m.w = RF(out + 8);
    m.h = RF(out + 12);
    if (m.w <= 0 || m.w > 4000 || m.h < 0 || m.h > 4000) return false;
    if (m.h == 0) m.h = 16;
    return true;
}

uint32_t FloatBits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

}  // namespace

namespace {

// a pause page item's text colour as the text draw (0x52A40) makes one: the record's colour (0..255) times the
// parents' colour (C0 and C1: state +0x3C..+0x48), alpha halved. Red pulses as the script's items do: alpha 1 to 0.4
// over 0.45 s and back over 0.6 s.
uint32_t PauseColour(bool red) {
    float rgba[4] = {100, 100, 100, 254};
    if (red) {
        rgba[0] = 230;
        rgba[1] = rgba[2] = 60;
        double t = std::fmod(Seconds(Now() - g_pause_since), 1.05);
        rgba[3] *= float(t < 0.45 ? 1.0 - 0.6 * t / 0.45 : 0.4 + 0.6 * (t - 0.45) / 0.6);
    }
    for (int p = 0; p <= kPauseList; p++)
        for (int i = 0; i < 4; i++) rgba[i] *= RF(g_pause_states[p] + 0x3C + i * 4);
    rgba[3] *= 0.5f;
    uint32_t colour = 0;
    for (int i = 0; i < 4; i++) colour |= uint32_t(std::clamp(rgba[i], 0.0f, 255.0f)) << (i * 8);
    return colour;
}

// 0x45B10 sets a font's colour: font +0x1C and its data's +0x20
void SetFontColour(uint32_t font, uint32_t colour) {
    kernel::W32(font + 0x1C, colour);
    kernel::W32(kernel::R32(font + 0x24) + 0x20, colour);
}

}  // namespace

void TextPrinted(X86Context&, uint32_t font, float, float, uint32_t) {
    // OPTIONS highlighted: CONTINUE and QUIT print grey, whatever the script painted (the text draw set the font's
    // colour just before)
    if (!g_printing_options && !g_drawing.empty() && g_pause_options && PauseFresh() && Readable(font + 0x24) &&
        (g_drawing.back() == g_pause_states[kPauseContinue] || g_drawing.back() == g_pause_states[kPauseQuit]))
        SetFontColour(font, PauseColour(false));
}

void TextDone(X86Context& ctx, uint32_t font, float x, float y, uint32_t text) {
    if (g_printing_options || g_drawing.empty() || !g_pause_states[kPauseQuit] || !PauseFresh() || !std::isfinite(x) ||
        !std::isfinite(y))
        return;
    uint32_t drawing = g_drawing.back();
    if (drawing == g_pause_states[kPauseContinue]) {  // CONTINUE: OPTIONS goes after QUIT, between the two
        g_continue_text = {};
        g_continue_text.valid = Measure(ctx, font, text, g_continue_text);
        g_continue_text.x = x;
        g_continue_text.y = y;
        return;
    }
    if (drawing != g_pause_states[kPauseQuit] || !g_continue_text.valid) return;
    Printed quit;
    if (!Measure(ctx, font, text, quit)) return;
    const Printed& c = g_continue_text;
    g_continue_text.valid = false;

    // the string, on the guest's stack below this call's
    uint32_t saved = ctx.esp;
    ctx.esp = (ctx.esp - 0x40) & ~0xFu;
    uint32_t str = ctx.esp;
    static const char kLabel[] = "OPTIONS";
    std::memcpy(kernel::HostPtr(str), kLabel, sizeof(kLabel));
    // a little larger than the game's items: the font's scale (font data +0x38, +0x3C, which the text draw sets before
    // each print), put back afterwards
    constexpr float kScale = 1.15f;
    uint32_t data = kernel::R32(font + 0x24);
    if (!Readable(data + 0x38, 8)) {
        ctx.esp = saved;
        return;
    }
    uint32_t old_sx = kernel::R32(data + 0x38), old_sy = kernel::R32(data + 0x3C);
    kernel::W32(data + 0x38, FloatBits(RF(data + 0x38) * kScale));
    kernel::W32(data + 0x3C, FloatBits(RF(data + 0x3C) * kScale));
    auto unscale = [&] {
        kernel::W32(data + 0x38, old_sx);
        kernel::W32(data + 0x3C, old_sy);
    };
    Printed o;
    if (!Measure(ctx, font, str, o)) {
        unscale();
        ctx.esp = saved;
        return;
    }
    // centred between the two, and on CONTINUE's line
    float centre = ((c.x + c.mx + c.w / 2) + (x + quit.mx + quit.w / 2)) / 2;
    o.x = centre - o.mx - o.w / 2;
    o.y = c.y + c.my + c.h / 2 - o.my - o.h / 2;

    // its colour as the game's items have theirs: red and pulsing while highlighted, else grey
    uint32_t colour = PauseColour(g_pause_options);
    // the font's colour, put back afterwards
    uint32_t old_font = kernel::R32(font + 0x1C), old_data = kernel::R32(data + 0x20);
    SetFontColour(font, colour);
    g_printing_options = true;
    uint32_t ecx = ctx.ecx;
    ctx.ecx = font;
    kernel::CallGuest(ctx, kPrint, {FloatBits(o.x), FloatBits(o.y), str});
    ctx.ecx = ecx;
    g_printing_options = false;
    kernel::W32(font + 0x1C, old_font);
    kernel::W32(data + 0x20, old_data);
    unscale();
    ctx.esp = saved;
}

namespace {

// ---- the boxes ----

int32_t SI(const Screen& s, int control, uint32_t offset) { return int32_t(R32(s.states[size_t(control)] + offset)); }

// the mission log's open mission (its levels show), -1 while the missions show
int OpenMission(const Screen& s) {
    if (SI(s, kLogMissions, 0x7C) != 0) return -1;
    int m = SI(s, kLogMissions, 0x78);
    return m >= 0 && m < 7 ? m : -1;
}
// a level row's index in its mission's list: the row-th that can be chosen (the list shows only those; D-Day's has
// no briefing, its flags are 0 1 1 0 0)
int LevelIndex(const Screen& s, int mission, int row) {
    int list = kLogLevels[mission];
    auto open = [&](int i) { return SI(s, list, 0x8C + 4 * uint32_t(i)) != 0; };
    for (int i = 0, n = 0; i < 5; i++)
        if (open(i) && n++ == row) return i;
    return -1;
}

// sends a browse button until the index at addr is target, all in this frame (the handlers run at once); wrap: the
// index wraps over that many, and the way round is the one whose items in between cost least (cost: one per index,
// null for none), the shorter on a tie; false when a button stops moving it
bool StepTo(X86Context& ctx, uint32_t info, int port, uint32_t addr, int32_t target, int less, int more, int wrap,
            const int* cost = nullptr) {
    int button = -1;
    for (int n = 0; n < 12; n++) {
        int32_t at = int32_t(R32(addr));
        if (at == target) return true;
        if (wrap <= 0) {
            button = target > at ? more : less;
        } else if (button < 0) {  // the way round, chosen once
            int ahead = ((target - at) % wrap + wrap) % wrap;
            int forward = 0, back = 0;
            for (int i = 1; cost && i < ahead; i++) forward += cost[(at + i) % wrap];
            for (int i = 1; cost && i < wrap - ahead; i++) back += cost[((at - i) % wrap + wrap) % wrap];
            button = forward < back || (forward == back && ahead <= wrap / 2) ? more : less;
        }
        SendHeld(ctx, info, port, button);
        if (int32_t(R32(addr)) == at) {
            g_held.clear();
            return false;
        }
        if (int32_t(R32(addr)) == target) {
            PlayHeld(ctx);  // the last step's sounds only
            return true;
        }
    }
    g_held.clear();
    return int32_t(R32(addr)) == target;
}

// the index an index kind's box is tied to: a control's state offset, and the browse buttons that step it
struct IndexAt {
    int control = -1;
    uint32_t offset = 0;
    uint32_t buttons = 0;  // bit per button
};
constexpr uint32_t kUpDown = 1u << kUp | 1u << kDown, kLeftRight = 1u << kLeft | 1u << kRight;
IndexAt IndexOf(Kind kind) {
    switch (kind) {
        case kLogAnswer: return {kLogQuestion, 0x70, kLeftRight};
        case kBonus: return {0, 0xD8, kUpDown};
        case kControllerOpt:
        case kAudioOpt: return {0, 0x78, kLeftRight};
        case kMedal: return {0, 0x78, kUpDown | kLeftRight};
        case kReturn: return {0, 0x7C, kUpDown};
        case kReturnAnswer: return {0, 0x94, kUpDown};
        default: return {};
    }
}

bool LogQuestion(const Screen& s) { return Enabled(s.states[kLogQuestion]); }

// a kItem box's option can be chosen now: on the pause screen, while its list is the one up (the first enabled of
// kKnown's lists; OPTIONS with the page's)
bool ItemLive(const Screen& s, int item) {
    if (!s.known) return true;
    for (const Choices& c : s.known->lists) {
        if (c.control >= int(s.count) || !Enabled(s.states[size_t(c.control)])) continue;
        if (item == kPauseOptions) return c.control == kPauseList;
        return std::find(c.items.begin(), c.items.end(), item) != c.items.end();
    }
    return false;
}

// the box's option shows and can be chosen now
bool BoxLive(const Screen& s, const UserBox& b) {
    switch (b.kind) {
        case kMainItem:  // not under the main menu's own dialog; the pistol only while it is active (else skipped)
            return !Enabled(s.states[kMainDialog]) && (b.a != kMainPistolIndex || SI(s, kMainPistol, 0) != 0);
        case kMission:
            return !LogQuestion(s) && OpenMission(s) < 0 && SI(s, kLogMissions, 0x88 + 4 * uint32_t(b.a)) != 0;
        case kLevel: return !LogQuestion(s) && OpenMission(s) == b.a && LevelIndex(s, b.a, b.b) >= 0;
        case kSave: return !LogQuestion(s);
        case kLogAnswer: return LogQuestion(s);
        case kBonus:  // unlocked: C0 +0x7C is an array [2][10] (data from +0x88), [0][code] is 1 once it is
            return SI(s, 0, 0x88 + 8 * uint32_t(b.a)) == 1;
        case kControllerOpt:
        case kAudioOpt:
        case kMedal: return true;
        case kReturn: return SI(s, 0, 0x8C) == 0 && (b.a != 1 || SI(s, 0, 0x80) != 0);  // continue only when offered
        case kReturnAnswer: return SI(s, 0, 0x8C) != 0;
        case kItem: return ItemLive(s, b.a);
        case kToggle: return true;
    }
    return false;
}

// the box's option is the highlighted one
bool BoxHere(const Screen& s, const UserBox& b) {
    switch (b.kind) {
        case kMainItem: return SI(s, 0, kMainIndex) == b.a;
        case kSave: return SI(s, kLogRoot, 0x74) == 1 && SI(s, kLogGames, 0x74) == b.a;
        case kMission:
            return SI(s, kLogRoot, 0x74) == 0 && OpenMission(s) < 0 && SI(s, kLogMissions, 0x78) == b.a;
        case kLevel:
            return SI(s, kLogRoot, 0x74) == 0 && OpenMission(s) == b.a &&
                   SI(s, kLogLevels[b.a], 0xA0) == LevelIndex(s, b.a, b.b);
        case kItem: return false;  // kItem screens browse with Current
        case kToggle: return true;
        default: {
            IndexAt at = IndexOf(b.kind);
            int32_t v = SI(s, at.control, at.offset);
            return v == b.a || (b.kind == kMedal && b.b >= 0 && v == b.b);
        }
    }
}

using Boxes = std::vector<const UserBox*>;

int DirectCurrent(const Screen& s, const Boxes& boxes) {
    for (size_t i = 0; i < boxes.size(); i++)
        if (BoxLive(s, *boxes[i]) && BoxHere(s, *boxes[i])) return int(i);
    return -1;
}

// an index kind: browse events, all in this frame, until the index is the box's. In a list (one pair of buttons) each
// step goes towards the target's index; on a grid (the medals) it tries the buttons that point from the highlighted
// option's box towards the target first (the last button that moved it when the highlighted option has no box). A
// button that leaves the index where it was is not tried there again. Only the last step's sounds play.
bool IndexGo(X86Context& ctx, uint32_t info, int port, const Screen& s, const Boxes& boxes, const UserBox& to) {
    IndexAt ia = IndexOf(to.kind);
    if (ia.control < 0) return false;
    uint32_t addr = s.states[size_t(ia.control)] + ia.offset;
    std::set<std::pair<int32_t, int>> dead;
    int last = -1;
    g_held.clear();
    for (int n = 0; n < 16; n++) {
        if (BoxHere(s, to)) {
            PlayHeld(ctx);
            return true;
        }
        int32_t at = int32_t(R32(addr));
        const UserBox* from = nullptr;
        for (const UserBox* b : boxes)
            if (b->kind == to.kind && BoxHere(s, *b)) from = b;
        std::vector<int> order;
        if (ia.buttons == kUpDown || ia.buttons == kLeftRight) {
            // a list: towards the target's index (a wrapping list gets there either way)
            int less = ia.buttons == kUpDown ? kUp : kLeft, more = ia.buttons == kUpDown ? kDown : kRight;
            bool up = to.a > at;
            order = {up ? more : less, up ? less : more};
        } else if (!from && last >= 0) {
            order.push_back(last);
        }
        float dx = 0, dy = 0;
        if (from) {
            dx = (to.x0 + to.x1 - from->x0 - from->x1) / 2;
            dy = (to.y0 + to.y1 - from->y0 - from->y1) / 2;
        }
        int h = dx >= 0 ? kRight : kLeft, v = dy >= 0 ? kDown : kUp;
        int h2 = h == kRight ? kLeft : kRight, v2 = v == kDown ? kUp : kDown;
        if (std::abs(dx) >= std::abs(dy)) order.insert(order.end(), {h, v, v2, h2});
        else order.insert(order.end(), {v, h, h2, v2});
        bool moved = false;
        for (int button : order) {
            if (!(ia.buttons & (1u << button)) || dead.count({at, button})) continue;
            SendHeld(ctx, info, port, button);
            if (int32_t(R32(addr)) != at) {
                last = button;
                moved = true;
                break;
            }
            dead.insert({at, button});
        }
        if (!moved) break;
    }
    bool here = BoxHere(s, to);
    if (here) PlayHeld(ctx);
    g_held.clear();
    return here;
}

bool DirectGo(X86Context& ctx, uint32_t info, int port, const Screen& s, const Boxes& boxes, const UserBox& b) {
    // the main menu: passing the pistol starts its animation (its sound is held back, the animation is not), so
    // the way round avoids it while it is live (the game skips it otherwise); the figurines a little less
    if (b.kind == kMainItem) {
        int cost[6] = {};
        cost[kMainMultiplayer] = 1;
        if (SI(s, kMainPistol, 0) != 0) cost[kMainPistolIndex] = 10;
        return StepTo(ctx, info, port, s.states[0] + kMainIndex, b.a, kLeft, kRight, 6, cost);
    }
    if (b.kind == kToggle) return true;
    if (b.kind != kSave && b.kind != kMission && b.kind != kLevel) return IndexGo(ctx, info, port, s, boxes, b);
    int page = b.kind == kSave ? 1 : 0;  // the mission log: the page first (Left and Right both switch it)
    if (SI(s, kLogRoot, 0x74) != page) {
        Send(ctx, info, port, page ? kRight : kLeft);
        if (SI(s, kLogRoot, 0x74) != page) return false;
    }
    switch (b.kind) {
        case kSave: return StepTo(ctx, info, port, s.states[kLogGames] + 0x74, b.a, kUp, kDown, 0);
        case kMission: return StepTo(ctx, info, port, s.states[kLogMissions] + 0x78, b.a, kUp, kDown, 0);
        case kLevel: {
            int index = LevelIndex(s, b.a, b.b);
            return index >= 0 && StepTo(ctx, info, port, s.states[kLogLevels[b.a]] + 0xA0, index, kUp, kDown, 0);
        }
        default: return false;
    }
}

// the mission log's state, logged when it changes (to check the tables against the game)
void LogMissionLog(const Screen& s) {
    char missions[8] = {}, levels[6] = {};
    for (int i = 0; i < 7; i++) missions[i] = SI(s, kLogMissions, 0x88 + 4 * uint32_t(i)) ? '1' : '0';
    int open = OpenMission(s);
    for (int i = 0; i < 5 && open >= 0; i++) levels[i] = SI(s, kLogLevels[open], 0x8C + 4 * uint32_t(i)) ? '1' : '0';
    char line[160];
    std::snprintf(line, sizeof(line), "page %d, mission %d (%s), missions %s, levels %s, row %d, game %d",
                  SI(s, kLogRoot, 0x74), SI(s, kLogMissions, 0x78), open < 0 ? "list" : "open", missions,
                  open >= 0 ? levels : "-", open >= 0 ? SI(s, kLogLevels[open], 0xA0) : -1, SI(s, kLogGames, 0x74));
    static std::string last;
    if (last != line) {
        last = line;
        LOGR("menu mouse: mission log %s", line);
    }
}

void Publish(bool pause, const Screen& s, uint32_t data, uint32_t entry, int cur, const Space& space,
             std::vector<Box> boxes) {
    std::lock_guard guard(g_boxes_lock);
    g_info = {true, pause, s.count, R32(data + 8), R32(data + 0x18), kernel::R16(entry + 2), kernel::R16(entry),
              cur, space.left, space.top, space.sx, space.sy};
    g_boxes = std::move(boxes);
}

// the pointer on a screen with hand-made boxes: hovering moves the selection straight to the box, a click selects
void DirectInput(X86Context& ctx, uint32_t info, int port, bool pause, const Screen& s, uint32_t data, uint32_t entry,
                 const Space& space, const Boxes& boxes) {
    if (s.log) LogMissionLog(s);
    auto live = [&] {
        std::vector<Item> items;
        for (size_t i = 0; i < boxes.size(); i++)
            if (BoxLive(s, *boxes[i]))
                items.push_back({int(i), {ShellToUnit(space, {boxes[i]->x0, boxes[i]->y0, boxes[i]->x1, boxes[i]->y1})}});
        return items;
    };
    std::vector<Item> items = live();
    int cur = DirectCurrent(s, boxes);

    float cx, cy, cw, ch;
    int hover = -1;
    bool moved = false;
    Recentre();
    bool shown = !KeyboardHidden() && Cursor(cx, cy, cw, ch);
    if (shown) {
        Frame f = FrameIn(cw, ch);
        int at = HitTest(items, (cx - f.x) / f.w, (cy - f.y) / f.h);
        hover = at >= 0 ? items[size_t(at)].control : -1;
        moved = g_game_track.Moved(cx, cy);
    }
    auto go = [&](int box) {
        DirectGo(ctx, info, port, s, boxes, *boxes[size_t(box)]);
        cur = DirectCurrent(s, boxes);
        return cur == box;
    };
    // hovering a box selects it at once; a pointer at rest leaves the keyboard's choice alone
    if (moved && hover >= 0 && hover != cur) go(hover);
    for (int n = TakeLeftClicks(); n > 0; n--) {
        if (!shown || hover < 0) continue;
        if (hover == cur || go(hover)) Send(ctx, info, port, kSelect);
        cur = DirectCurrent(s, boxes);
    }
    for (int n = TakeRightClicks(); n > 0; n--) {
        if (s.main && !Enabled(s.states[kMainDialog])) {
            pcmenu::AskQuit();
            break;
        }
        Send(ctx, info, port, kBack);
        Send(ctx, info, port, kBack2);
    }
    for (int notches = TakeWheel(); notches != 0; notches += notches > 0 ? -1 : 1)
        Send(ctx, info, port, notches > 0 ? kUp : kDown);

    items = live();  // a click may have changed what shows
    cur = DirectCurrent(s, boxes);
    std::vector<Box> view;
    for (const Item& i : items) view.push_back({i.rects[0], i.control == hover ? 2 : i.control == cur ? 1 : 0});
    Publish(pause, s, data, entry, cur, space, std::move(view));
}

// ---- the pause page's OPTIONS ----

// to CONTINUE, OPTIONS or QUIT (target: kPauseContinue, kPauseOptions, kPauseQuit), and select it. The game's own
// browse events (one a call) move between CONTINUE and QUIT, with its sound and painting; OPTIONS is entered with a
// browse event towards the other item, for the sound, then painted over.
void PauseGo(X86Context& ctx, uint32_t info, int port, const Screen& s, int target, bool select) {
    int index = int32_t(R32(s.states[kPauseList] + kPauseIndex)) == 1 ? 1 : 0;
    if (target == kPauseOptions) {
        if (!g_pause_options) {
            Send(ctx, info, port, index == 0 ? kRight : kLeft);
            g_pause_options = true;
            g_pause_since = Now();
        }
        if (select) pcmenu::OpenPagePaused();
        return;
    }
    int want = target == kPauseQuit ? 1 : 0;
    int toward = want ? kRight : kLeft;
    if (g_pause_options) {
        g_pause_options = false;
        // the script paints (and sounds) only when its index differs from the one it painted last (C1 +0x78): a
        // browse event towards an end it is already at then repaints it
        if (index == want) kernel::W32(s.states[kPauseList] + kPausePainted, uint32_t(1 - want));
        Send(ctx, info, port, toward);
    } else if (index != want) {
        Send(ctx, info, port, toward);
    }
    if (select) Send(ctx, info, port, kSelect);
}

// each pause studio input: whether the page is up, the keyboard's moves, OPTIONS kept painted over
void PauseFrame(X86Context& ctx, uint32_t info, int port, const Screen& s) {
    bool up = s.known == &kKnown[0] && s.count > kPauseAbort && Enabled(s.states[kPauseList]) &&
              !Enabled(s.states[kPauseAbort]);
    if (!up || !PauseFresh()) {  // a new pause starts on CONTINUE, as the game's own page does
        g_pause_options = false;
        g_continue_text.valid = false;
    }
    if (!up) {
        g_pause_index = -1;
        g_pause_request = 0;
        std::memset(g_pause_states, 0, sizeof(g_pause_states));
        return;
    }
    for (int c = 0; c <= kPauseQuit; c++) g_pause_states[c] = s.states[size_t(c)];
    g_pause_time = Now();
    int move = g_pause_request.exchange(0);
    if (move == kPauseBack || move == kPauseForward) {
        // CONTINUE, OPTIONS, QUIT, left to right
        int at = g_pause_options ? 1 : int32_t(R32(s.states[kPauseList] + kPauseIndex)) == 1 ? 2 : 0;
        at = std::clamp(at + (move == kPauseForward ? 1 : -1), 0, 2);
        const int targets[3] = {kPauseContinue, kPauseOptions, kPauseQuit};
        PauseGo(ctx, info, port, s, targets[at], false);
    } else if (move == kPauseToContinue || move == kPauseResume) {
        PauseGo(ctx, info, port, s, kPauseContinue, move == kPauseResume);
    }
    g_pause_index = int32_t(R32(s.states[kPauseList] + kPauseIndex)) == 1 ? 1 : 0;
}

}  // namespace

int PauseIndex() { return PauseFresh() ? g_pause_index.load() : -1; }
bool PauseOptions() { return PauseIndex() >= 0 && g_pause_options; }
void PauseRequest(PauseMove move) { g_pause_request = move; }

void StudioInput(X86Context& ctx, uint32_t studio) {
    if (!kernel::g_base) return;
    bool pause = studio == kPauseStudio;
    if (!pause && studio != kShellStudio) return;
    if (pause && !kernel::G<uint8_t>(kPaused)) return;
    ForgetRegions();
    uint32_t info = R32(studio);
    if (!Readable(info, 0x60) || kernel::R32(info) != kUisMagic) return;
    int64_t now = Now();
    g_menu_time = now;
    if (!pause) g_shell_time = now;

    // the current screen: the top modal's, else the studio's current one (as UISProcessEvent finds it)
    uint32_t screens = R32(info + 0x30), screen_count = R32(info + 0x2C), current = R32(info + 0x24);
    if (uint32_t modals = R32(info + 0x50); modals && modals < 64) {
        uint32_t modal = R32(info + 0x54) + (modals - 1) * 40;
        uint16_t id = uint16_t(R32(modal + 0x24)), group = uint16_t(R32(modal + 0x24) >> 16);
        for (uint32_t i = 0; i < screen_count && i < 256; i++) {
            uint32_t entry = screens + i * 12;
            if (Readable(entry, 12) && kernel::R16(entry) == group && kernel::R16(entry + 2) == id) current = i;
        }
    }
    if (current >= screen_count || screen_count > 256) return;
    uint32_t data = R32(screens + current * 12 + 8);
    if (!Readable(data, 0x20)) return;
    const Screen& s = Analyse(data);
    if (!s.count) return;
    int32_t locked = int32_t(R32(kLockedPort));
    int port = locked >= 0 && locked < 4 ? locked : 0;
    if (pause) PauseFrame(ctx, info, port, s);
    if (pcmenu::Overlay()) {  // the PC options page or the quit question has the mouse
        g_nav.target = -1;
        return;
    }
    // the screen's boxes: tied to an index (DirectInput), or to controls browsed to with the learned moves (below)
    Boxes boxes;
    bool direct = false;
    for (const UserBox& b : kBoxes) {
        if (b.sig != s.sig || (b.sig == kPauseSig) != pause) continue;
        boxes.push_back(&b);
        if (b.kind != kItem) direct = true;
    }
    Space space = ReadSpace();
    uint32_t entry = screens + current * 12;

    if (g_nav.data != data) {
        g_nav = Nav{};
        g_nav.data = data;
    }
    if (direct) {
        DirectInput(ctx, info, port, pause, s, data, entry, space, boxes);
        return;
    }
    std::vector<Item> items;  // the live boxes, by the item they stand for
    for (const UserBox* b : boxes)
        if (BoxLive(s, *b)) items.push_back({b->a, {ShellToUnit(space, {b->x0, b->y0, b->x1, b->y1})}});
    const Choices* list = nullptr;
    int cur = Current(s, &list);

    // the pointer
    float cx, cy, cw, ch;
    int hover = -1;
    bool moved = false;
    Recentre();
    bool shown = !KeyboardHidden() && Cursor(cx, cy, cw, ch);
    if (shown) {
        Frame f = FrameIn(cw, ch);
        float u = (cx - f.x) / f.w, v = (cy - f.y) / f.h;
        int at = HitTest(items, u, v);
        hover = at >= 0 ? items[size_t(at)].control : -1;
        moved = g_game_track.Moved(cx, cy);
    }
    if (g_key_time.load() > g_nav.started && g_nav.target >= 0) g_nav.target = -1;  // the keyboard took over

    auto select = [&] {
        if (cur == kPcBox) pcmenu::OpenPage();
        else if (cur == kPauseOptions) pcmenu::OpenPagePaused();
        else Send(ctx, info, port, kSelect);
    };
    auto go = [&](int target, bool then_select) {
        g_nav.target = target;
        g_nav.select = then_select;
        g_nav.steps = 0;
        g_nav.started = now;
    };

    // hovering a new item browses to it; resting leaves the keyboard's choice alone
    if (moved && hover != -1 && hover != cur && hover != g_nav.target) go(hover, false);
    else if (moved && hover != -1 && hover == cur && !g_nav.select) g_nav.target = -1;

    for (int n = TakeLeftClicks(); n > 0; n--) {
        if (!shown) continue;
        if (hover != -1 && hover == cur) select();
        else if (hover != -1) go(hover, true);
    }
    for (int n = TakeRightClicks(); n > 0; n--) {
        if (s.main && !Enabled(s.states[kMainDialog])) {
            pcmenu::AskQuit();
            return;
        }
        if (cur == kPcBox) {
            pcmenu::SelectBox(false);
            continue;
        }
        if (list && list->back >= 0) {  // the pause page: back is Continue
            go(list->items[size_t(list->back)], true);
            continue;
        }
        g_nav.target = -1;
        Send(ctx, info, port, kBack);
        Send(ctx, info, port, kBack2);
    }
    for (int notches = TakeWheel(); notches != 0; notches += notches > 0 ? -1 : 1) {
        g_nav.target = -1;
        if (PauseIndex() >= 0 && list && list->control == kPauseList) {  // the pause page, through OPTIONS
            g_pause_request = notches > 0 ? kPauseBack : kPauseForward;
            PauseFrame(ctx, info, port, s);
            cur = Current(s, &list);
        } else {
            Send(ctx, info, port, notches > 0 ? kUp : kDown);
        }
    }

    // a browse event sent last frame: wait for the highlight to move, and learn where it went
    if (g_nav.button >= 0) {
        EdgeKey k{s.sig, g_nav.from, g_nav.button};
        if (cur != g_nav.from && cur != -1) {
            g_edges[k] = cur;
            g_fails.erase(k);
            g_nav.button = -1;
        } else if (++g_nav.wait > kWaitFrames) {
            g_fails[k]++;
            g_nav.button = -1;
        }
    }
    // towards the target: as many steps in this frame as show at once (a script's handler moves the highlight as it
    // runs); a step that does not show at once is waited for over the next frames, as above
    for (int pass = 0; pass < kMaxSteps && g_nav.target != -1 && g_nav.button < 0; pass++) {
        if (cur == g_nav.target) {
            if (g_nav.select) select();
            g_nav.target = -1;
        } else if (PauseIndex() >= 0 && list && list->control == kPauseList) {
            // the pause page: straight to CONTINUE, OPTIONS or QUIT
            PauseGo(ctx, info, port, s, g_nav.target, false);
            cur = Current(s, &list);
            if (cur != g_nav.target) g_nav.target = -1;
        } else if (g_nav.target == kPcBox && cur == kControllerItem) {
            pcmenu::SelectBox(true);  // the PC box is the Controller box's neighbour, kept by pc_menu.cpp
            cur = Current(s, &list);
        } else if (cur == kPcBox) {
            pcmenu::SelectBox(false);  // back to the Controller box, then on from there
            cur = Current(s, &list);
        } else if (cur == -1 || ++g_nav.steps > kMaxSteps) {
            g_nav.target = -1;
        } else {
            int goal = g_nav.target == kPcBox ? kControllerItem : g_nav.target;
            int button = NextButton(s, cur, goal, items);
            if (button < 0) {
                g_nav.target = -1;
                break;
            }
            Send(ctx, info, port, button);
            int now_at = Current(s, &list);
            EdgeKey k{s.sig, cur, button};
            if (now_at != cur && now_at != -1) {  // it showed at once
                g_edges[k] = now_at;
                g_fails.erase(k);
                cur = now_at;
            } else {
                g_nav.from = cur;
                g_nav.button = button;
                g_nav.wait = 0;
            }
        }
    }

    std::vector<Box> view;
    for (const Item& i : items)
        for (const Rect& r : i.rects)
            view.push_back({r, i.control == g_nav.target ? 3 : i.control == hover ? 2 : i.control == cur ? 1 : 0});
    Publish(pause, s, data, entry, cur, space, std::move(view));
}

}  // namespace menumouse
