// IN PROGRESS: the main menu and the mission log use boxes marked out by hand (kMainBoxes, kLogBoxes, from the dev
// build's box editor) and move the game's own selection index straight to them. The other screens still use the
// first pass (Analyse, Place: items and areas found from the screen's data) until their boxes are made.
//
// The mouse in the game's menus (docs/menu_mouse.md). The front end and the pause screen run on EA's UI studio (UIS):
// each IStudio turns the controller's buttons into studio events every frame (0x51690) and the screen's scripts move
// the highlight. Here, after that input step, the pointer is hit-tested against the current screen's items and the
// studio is sent the same events a controller would (UISProcessEvent, 0x4F0B0): browse events, one a frame, until the
// hovered item is the highlighted one, select (7) on a click, back (6, 9) on a right click. A screen's items, and
// which of them is highlighted, are read from its live data; nothing is per screen except the pause screen's two
// choice lists, whose highlight is a colour.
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

// ---- text the studios print (game thread) ----

struct Text {
    std::vector<uint32_t> controls;  // the states of the controls being drawn, outermost first
    Rect rect;                       // the guest's screen pixels
};
std::vector<uint32_t> g_drawing;  // the control states the studio is drawing (Transform)
std::vector<Text> g_printed;      // since the last studio input
std::vector<Text> g_texts;        // the last frame's
std::set<uint32_t> g_text_states; // only text drawn inside these controls (the current screen's items) is measured
int64_t g_texts_time = 0;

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
// what the font printed this frame, in the guest's screen pixels: CONTINUE (to place OPTIONS), OPTIONS (for the pointer)
struct Printed {
    bool valid = false;
    float x = 0, y = 0;     // where it was printed
    float mx = 0, my = 0;   // the measure's offset
    float w = 0, h = 0;
};
Printed g_continue_text, g_options_text;
bool g_printing_options = false;

// the Options screen (pc_menu.cpp): its Controller box, and the PC box added beside it
constexpr uint32_t kOptions[3] = {23, 14, 2};
constexpr int kControllerItem = 5;
constexpr int kPcBox = -2;  // the PC box's item number
// the main menu: Back there asks to quit (pc_menu.cpp) unless its own dialog (control 29) is up
constexpr uint32_t kMain[3] = {37, 31, 2};
constexpr int kMainDialog = 29;
// Screens with boxes marked out by hand (the dev build's box editor, menu_boxes.toml), in the shell's 640 x 448 space.
// Their selection is the screen script's own index, read from its state, and the pointer moves it straight to the
// box: the browse events are sent one after another in the same frame until the index is the box's (the scripts'
// handlers run at once, so the steps between never show).
enum BoxKind { kMainItem, kMission, kLevel, kSave };
struct DirectBox {
    BoxKind kind;
    int a, b;  // main menu: index; mission: index; level: mission, row; save list: index
    float x0, y0, x1, y1;
};
// the main menu (master_main): C0 +0x74 is the index, Left/Right step it (wrapping over 6: C1 Options, C17
// multiplayer, C4 Play, C13 the pistol's place, C7 records, C10 Gallery; C13 is skipped while it is inactive)
constexpr int kMainIndex = 0x74;
constexpr int kMainPistol = 13;
constexpr int kMainMultiplayer = 1;  // the figurines' index
constexpr int kMainPistolIndex = 3;  // the pistol's index (next mission)
const DirectBox kMainBoxes[] = {
    {kMainItem, 0, 0, 0.50f, 159.00f, 97.50f, 257.00f},     // headphones: Options
    {kMainItem, 2, 0, 162, 149, 395, 277},                  // folder: Play
    {kMainItem, 3, 0, 400, 132, 515, 228},                  // the pistol's place
    {kMainItem, 4, 0, 372, 4, 612, 128},                    // latched box: personal records
    {kMainItem, 5, 0, 537.00f, 138.50f, 639.00f, 279.50f},  // film reel: Gallery
    // index 1, the figurines (multiplayer), left out for now
};
// the mission log (missionlog): C0 +0x74 the page (0 the missions or a mission's levels, 1 the game list), which
// Left/Right switch. C2 the mission list: +0x78 the mission, +0x7C 1 while the missions show (0: a mission's
// levels), +0x88 the missions' available flags (7). C3, C32, ... the missions' level lists: +0xA0 the row,
// +0x8C the rows' flags (5). C217 the game list (save, load, new, delete): +0x74 the index. Up/Down step them.
constexpr uint32_t kLog[3] = {243, 142, 2};
constexpr int kLogRoot = 0, kLogMissions = 2, kLogGames = 217;
constexpr int kLogLevels[7] = {3, 32, 61, 90, 119, 148, 187};
const DirectBox kLogBoxes[] = {
    {kMission, 0, 0, 108.50f, 99.19f, 208.50f, 126.19f},   // D-Day
    {kMission, 1, 0, 108.50f, 137.81f, 304.50f, 166.81f},  // Storming the Port
    {kMission, 2, 0, 109.75f, 175.89f, 313.75f, 207.89f},  // Needle in a Haystack
    {kMission, 3, 0, 111.25f, 215.14f, 342.25f, 248.14f},  // Bridges
    {kMission, 4, 0, 110.00f, 255.91f, 278.00f, 287.91f},  // Rolling Thunder
    {kMission, 5, 0, 111.75f, 296.48f, 293.75f, 327.48f},  // Horton's Nest
    {kSave, 0, 0, 385.75f, 330.54f, 504.75f, 347.54f},     // save game
    {kSave, 1, 0, 387.25f, 350.77f, 509.25f, 367.77f},     // load game
    {kSave, 2, 0, 386.75f, 370.61f, 498.75f, 387.61f},     // new game
    {kSave, 3, 0, 386.25f, 390.66f, 530.25f, 407.66f},     // delete game
    // the levels, by mission and row (missions 2 to 6 start with their briefing; D-Day has none)
    {kLevel, 0, 0, 157.25f, 140.68f, 307.25f, 169.68f},
    {kLevel, 0, 1, 158.75f, 181.43f, 288.75f, 210.43f},
    {kLevel, 1, 0, 155.00f, 142.36f, 232.00f, 172.36f},
    {kLevel, 1, 1, 159.50f, 180.19f, 303.50f, 211.19f},
    {kLevel, 1, 2, 159.00f, 220.44f, 271.00f, 252.44f},
    {kLevel, 1, 3, 160.00f, 260.77f, 301.00f, 291.77f},
    {kLevel, 1, 4, 159.75f, 301.46f, 312.75f, 330.46f},
    {kLevel, 2, 0, 157.00f, 144.48f, 230.00f, 171.48f},
    {kLevel, 2, 1, 158.75f, 181.31f, 288.75f, 211.31f},
    {kLevel, 2, 2, 158.75f, 220.63f, 304.75f, 249.63f},
    {kLevel, 2, 3, 159.75f, 260.96f, 327.75f, 290.96f},
    {kLevel, 3, 0, 156.75f, 143.36f, 230.75f, 171.36f},
    {kLevel, 3, 1, 159.75f, 181.31f, 299.75f, 211.31f},
    {kLevel, 3, 2, 159.50f, 221.82f, 268.50f, 249.82f},
    {kLevel, 3, 3, 159.00f, 261.39f, 299.00f, 290.39f},
    {kLevel, 4, 0, 156.50f, 142.73f, 230.50f, 170.73f},
    {kLevel, 4, 1, 157.25f, 180.38f, 241.25f, 210.38f},
    {kLevel, 4, 2, 159.25f, 222.82f, 333.25f, 248.82f},
    {kLevel, 4, 3, 158.75f, 261.20f, 234.75f, 289.20f},
    {kLevel, 5, 0, 156.00f, 141.73f, 231.00f, 171.73f},
    {kLevel, 5, 1, 161.00f, 182.12f, 335.00f, 209.12f},
    {kLevel, 5, 2, 160.00f, 222.57f, 266.00f, 249.57f},
    {kLevel, 5, 3, 159.50f, 260.70f, 295.50f, 291.70f},
    {kLevel, 5, 4, 160.00f, 301.40f, 305.00f, 329.40f},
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

uint32_t Sig(uint32_t controls, uint32_t maps, uint32_t objects) { return controls | maps << 12 | objects << 24; }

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
    s.options = sig == Sig(kOptions[0], kOptions[1], kOptions[2]);
    s.main = sig == Sig(kMain[0], kMain[1], kMain[2]);
    s.log = sig == Sig(kLog[0], kLog[1], kLog[2]);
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

// a control's placement: position (+8, +0xC), pivot (+0x14, +0x18), scale (+0x2C, +0x30); rotation is left out
struct Affine {
    float sx = 1, sy = 1, tx = 0, ty = 0;
    float X(float x) const { return sx * x + tx; }
    float Y(float y) const { return sy * y + ty; }
};
Affine Local(uint32_t state) {
    if (!Readable(state, 0x34)) return {};
    float px = RF(state + 8), py = RF(state + 0xC), vx = RF(state + 0x14), vy = RF(state + 0x18);
    float sx = RF(state + 0x2C), sy = RF(state + 0x30);
    if (sx == 0) sx = 1;
    if (sy == 0) sy = 1;
    return {sx, sy, px + vx - sx * vx, py + vy - sy * vy};
}
Affine Then(const Affine& outer, const Affine& inner) {
    return {outer.sx * inner.sx, outer.sy * inner.sy, outer.sx * inner.tx + outer.tx, outer.sy * inner.ty + outer.ty};
}
Affine World(const Screen& s, int control) {
    std::vector<int> chain;
    for (int c = control, guard = 0; c >= 0 && guard < 64; c = s.parent[size_t(c)], guard++) chain.push_back(c);
    Affine a;
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) a = Then(a, Local(s.states[size_t(*it)]));
    return a;
}

// the polygons a control and its children draw (plugin 0; records of 4 vertices of u, v, x, y, z, colour from +8),
// in the shell's space, whether or not they show now: a highlight is often hidden until its item is highlighted
void Polygons(const Screen& s, int control, const Affine& at, std::vector<Rect>& out, int depth = 0) {
    if (depth > 16 || control < 0 || control >= int(s.count)) return;
    uint32_t entry = Ptr(s.data, R32(s.data + 4)) + uint32_t(control) * 20;
    uint32_t map_count = R32(entry + 4), map_list = Ptr(s.data, R32(entry + 8));
    for (uint32_t m = 0; m < map_count && m < 256; m++) {
        uint32_t map = Ptr(s.data, R32(map_list + m * 4));
        uint32_t actions = R32(map + 4), list = Ptr(s.data, R32(map + 8));
        for (uint32_t a = 0; a < actions && a < 256; a++) {
            uint32_t action = list + a * 8;
            if (!Readable(action, 8)) break;
            uint16_t type = kernel::R16(action);
            uint32_t value = kernel::R32(action + 4);
            if (type == 0xFFFF) {
                if (value < s.count && s.parent[value] == control)
                    Polygons(s, int(value), Then(at, Local(s.states[value])), out, depth + 1);
            } else if (type == 0) {
                uint32_t record = Ptr(s.data, value);
                if (!Readable(record, 0x70)) continue;
                Rect r{1e9f, 1e9f, -1e9f, -1e9f};
                for (uint32_t v = 0; v < 4; v++) {
                    float x = RF(record + 0x10 + v * 24), y = RF(record + 0x14 + v * 24);
                    r.x0 = std::min(r.x0, at.X(x));
                    r.y0 = std::min(r.y0, at.Y(y));
                    r.x1 = std::max(r.x1, at.X(x));
                    r.y1 = std::max(r.y1, at.Y(y));
                }
                if (r.Valid() && r.x0 > -1000 && r.x1 < 2000 && r.y0 > -1000 && r.y1 < 2000) out.push_back(r);
            }
        }
    }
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

bool Enabled(uint32_t state);

std::vector<Item> Place(const Screen& s, const Space& space) {
    std::vector<Item> items;
    if (s.main) {  // only while the main menu's own dialog is up (the desk is a direct screen): placed by its text
        for (int c : s.items) {
            Item item{c, {}};
            if (c == kMainDialog) {
                uint32_t state = s.states[size_t(c)];
                for (const Text& t : g_texts)
                    if (std::find(t.controls.begin(), t.controls.end(), state) != t.controls.end())
                        item.rects.push_back(
                            {t.rect.x0 / space.w, t.rect.y0 / space.h, t.rect.x1 / space.w, t.rect.y1 / space.h});
            }
            items.push_back(std::move(item));
        }
        return items;
    }
    std::vector<std::vector<Rect>> polys(s.items.size());
    std::map<std::tuple<int, int, int, int>, int> uses;  // a rectangle every item has is a shared slot, not the item
    auto key = [](const Rect& r) {
        return std::make_tuple(int(std::lround(r.x0)), int(std::lround(r.y0)), int(std::lround(r.x1)), int(std::lround(r.y1)));
    };
    for (size_t i = 0; i < s.items.size(); i++) {
        int c = s.items[i];
        Polygons(s, c, World(s, c), polys[i]);
        std::set<std::tuple<int, int, int, int>> mine;
        for (const Rect& r : polys[i]) mine.insert(key(r));
        for (const auto& k : mine) uses[k]++;
    }
    for (size_t i = 0; i < s.items.size(); i++) {
        Item item{s.items[i], {}};
        for (const Rect& r : polys[i]) {
            if (s.items.size() > 1 && uses[key(r)] > 1) continue;
            if (r.Area() > 0.6f * kShellW * kShellH) continue;  // a backdrop
            item.rects.push_back(ShellToUnit(space, r));
        }
        uint32_t state = s.states[size_t(item.control)];
        for (const Text& t : g_texts) {
            if (std::find(t.controls.begin(), t.controls.end(), state) == t.controls.end()) continue;
            item.rects.push_back({t.rect.x0 / space.w, t.rect.y0 / space.h, t.rect.x1 / space.w, t.rect.y1 / space.h});
        }
        items.push_back(std::move(item));
    }
    if (s.options) {  // the PC box, on the blank radio above the Controller box
        const float* b = pcmenu::BoxRect();
        items.push_back({kPcBox, {ShellToUnit(space, {b[0], b[1], b[2], b[3]})}});
    }
    if (g_pause_index >= 0 && PauseFresh() && g_options_text.valid) {  // the pause page's OPTIONS, as it was printed
        const Printed& t = g_options_text;
        float x0 = t.x + t.mx, y0 = t.y + t.my;
        items.push_back({kPauseOptions, {{x0 / space.w, y0 / space.h, (x0 + t.w) / space.w, (y0 + t.h) / space.h}}});
    }
    return items;
}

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

void TextPrinted(X86Context& ctx, uint32_t font, float x, float y, uint32_t text) {
    // OPTIONS highlighted: CONTINUE and QUIT print grey, whatever the script painted (the text draw set the font's
    // colour just before)
    if (!g_printing_options && !g_drawing.empty() && g_pause_options && PauseFresh() && Readable(font + 0x24) &&
        (g_drawing.back() == g_pause_states[kPauseContinue] || g_drawing.back() == g_pause_states[kPauseQuit]))
        SetFontColour(font, PauseColour(false));
    if (g_printing_options || g_drawing.empty() || g_text_states.empty()) return;
    bool wanted = false;
    for (uint32_t state : g_drawing)
        if (g_text_states.count(state)) wanted = true;
    if (!wanted || !std::isfinite(x) || !std::isfinite(y)) return;
    Printed m;
    if (!Measure(ctx, font, text, m)) return;
    float mx = m.mx, my = m.my, w = m.w, h = m.h;
    Text t{g_drawing, {x + mx, y + my, x + mx + w, y + my + h}};
    if (g_printed.size() < 512) g_printed.push_back(std::move(t));
    static int told = 0;
    if (told < 6) {
        told++;
        LOGR("menu mouse: text \"%.24s\" at %.1f, %.1f: %.1f x %.1f (offset %.1f, %.1f)",
             reinterpret_cast<const char*>(kernel::HostPtr(text)), x, y, w, h, mx, my);
    }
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
    o.valid = true;
    g_options_text = o;
}

namespace {

// ---- screens with hand-made boxes (kMainBoxes, kLogBoxes) ----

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

bool BoxLive(const Screen& s, const DirectBox& b) {
    switch (b.kind) {
        case kMainItem: return b.a != 3 || SI(s, kMainPistol, 0) != 0;  // the game skips it while it is inactive
        case kMission: return OpenMission(s) < 0 && SI(s, kLogMissions, 0x88 + 4 * uint32_t(b.a)) != 0;
        case kLevel: return OpenMission(s) == b.a && LevelIndex(s, b.a, b.b) >= 0;
        case kSave: return true;
    }
    return false;
}

bool BoxHere(const Screen& s, const DirectBox& b) {
    switch (b.kind) {
        case kMainItem: return SI(s, 0, kMainIndex) == b.a;
        case kSave: return SI(s, kLogRoot, 0x74) == 1 && SI(s, kLogGames, 0x74) == b.a;
        case kMission:
            return SI(s, kLogRoot, 0x74) == 0 && OpenMission(s) < 0 && SI(s, kLogMissions, 0x78) == b.a;
        case kLevel:
            return SI(s, kLogRoot, 0x74) == 0 && OpenMission(s) == b.a &&
                   SI(s, kLogLevels[b.a], 0xA0) == LevelIndex(s, b.a, b.b);
    }
    return false;
}

int DirectCurrent(const Screen& s, const DirectBox* boxes, size_t count) {
    for (size_t i = 0; i < count; i++)
        if (BoxHere(s, boxes[i])) return int(i);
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

bool DirectGo(X86Context& ctx, uint32_t info, int port, const Screen& s, const DirectBox& b) {
    // the main menu: passing the pistol starts its animation (its sound is held back, the animation is not), so
    // the way round avoids it while it is live (the game skips it otherwise); the figurines a little less
    if (b.kind == kMainItem) {
        int cost[6] = {};
        cost[kMainMultiplayer] = 1;
        if (SI(s, kMainPistol, 0) != 0) cost[kMainPistolIndex] = 10;
        return StepTo(ctx, info, port, s.states[0] + kMainIndex, b.a, kLeft, kRight, 6, cost);
    }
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
                 const Space& space, const DirectBox* boxes, size_t count) {
    if (s.log) LogMissionLog(s);
    auto live = [&] {
        std::vector<Item> items;
        for (size_t i = 0; i < count; i++)
            if (BoxLive(s, boxes[i]))
                items.push_back({int(i), {ShellToUnit(space, {boxes[i].x0, boxes[i].y0, boxes[i].x1, boxes[i].y1})}});
        return items;
    };
    std::vector<Item> items = live();
    int cur = DirectCurrent(s, boxes, count);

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
        DirectGo(ctx, info, port, s, boxes[size_t(box)]);
        cur = DirectCurrent(s, boxes, count);
        return cur == box;
    };
    // hovering a box selects it at once; a pointer at rest leaves the keyboard's choice alone
    if (moved && hover >= 0 && hover != cur) go(hover);
    for (int n = TakeLeftClicks(); n > 0; n--) {
        if (!shown || hover < 0) continue;
        if (hover == cur || go(hover)) Send(ctx, info, port, kSelect);
        cur = DirectCurrent(s, boxes, count);
    }
    for (int n = TakeRightClicks(); n > 0; n--) {
        if (s.main) {
            pcmenu::AskQuit();
            break;
        }
        Send(ctx, info, port, kBack);
        Send(ctx, info, port, kBack2);
    }
    for (int notches = TakeWheel(); notches != 0; notches += notches > 0 ? -1 : 1)
        Send(ctx, info, port, notches > 0 ? kUp : kDown);

    items = live();  // a click may have changed what shows
    cur = DirectCurrent(s, boxes, count);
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
        g_options_text.valid = false;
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
    // the text drawn since the last frame
    if (!g_printed.empty() || Seconds(now - g_texts_time) > 0.1) {
        g_texts.swap(g_printed);
        g_printed.clear();
        g_texts_time = now;
    }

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
    g_text_states.clear();
    if (!s.count) return;
    int32_t locked = int32_t(R32(kLockedPort));
    int port = locked >= 0 && locked < 4 ? locked : 0;
    if (pause) PauseFrame(ctx, info, port, s);
    if (pcmenu::Overlay()) {  // the PC options page or the quit question has the mouse
        g_nav.target = -1;
        return;
    }
    // the main menu (unless its own dialog is up) and the mission log have hand-made boxes
    const DirectBox* direct = nullptr;
    size_t direct_count = 0;
    if (s.main && !Enabled(s.states[kMainDialog])) {
        direct = kMainBoxes;
        direct_count = std::size(kMainBoxes);
    } else if (s.log) {
        direct = kLogBoxes;
        direct_count = std::size(kLogBoxes);
    }
    if (s.main) g_text_states.insert(s.states[kMainDialog]);  // its dialog is placed by its text
    else if (!direct)
        for (int c : s.items) g_text_states.insert(s.states[size_t(c)]);
    Space space = ReadSpace();
    uint32_t entry = screens + current * 12;

    if (g_nav.data != data) {
        g_nav = Nav{};
        g_nav.data = data;
    }
    if (direct) {
        DirectInput(ctx, info, port, pause, s, data, entry, space, direct, direct_count);
        return;
    }
    std::vector<Item> items = Place(s, space);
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
        else if (items.empty()) Send(ctx, info, port, kSelect);  // a screen without items: a click is A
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
