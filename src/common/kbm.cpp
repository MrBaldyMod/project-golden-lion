// Keyboard and mouse as a virtual controller on port 1, merged with a real controller there if one is plugged in.
// The keys are read while the game window has focus; each action's keys come from [controls] in settings.toml, over
// the defaults in settings.default.toml. The mouse, from raw input while the cursor is captured (on focus
// or a click in the window; Alt+Tab releases it), turns the player through the look hooks (mouse_look.cpp) in play,
// is the pointer in menus (menu_mouse.cpp), and moves the right stick elsewhere.
#include "kbm.h"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <toml++/toml.hpp>

#include "app/app.h"
#include "core/log.h"
#include "menu_mouse.h"
#include "pc_menu.h"
#include "settings_default.h"  // kDefaultSettings, settings.default.toml as the build embeds it

namespace kbm {

namespace {

// buttons bits as input::Pad holds them
constexpr uint16_t kDpadUp = 1 << 0, kDpadDown = 1 << 1, kDpadLeft = 1 << 2, kDpadRight = 1 << 3;
constexpr uint16_t kStart = 1 << 4, kBack = 1 << 5, kLeftThumb = 1 << 6, kRightThumb = 1 << 7;
// analog[] indices
enum AnalogIndex : int { kA, kB, kX, kY, kBlack, kWhite, kLeftTrigger, kRightTrigger };

// what an action presses on the virtual controller
struct Target {
    // buttons bit, analog[] index, the left stick's direction, a scope zoom step (+1 in, -1 out; mouse_look.cpp
    // takes these, the controller has none), a weapon category (1 primary, 2 pistol, 3 special, 4 grenade;
    // src/game/hooks.cpp takes these), walk (the movement keys move the stick only part of the way) or a hotkey of
    // ours (Hotkey, quick_save.cpp; the controller has none)
    enum Kind { Button, Analog, StickX, StickY, Zoom, Weapon, Walk, Hotkey } kind;
    int value;
};
// keys: virtual-key codes, and these for the wheel
constexpr int kWheelUp = 0x100, kWheelDown = 0x101;
struct Action {
    const char* name;  // key in [controls]
    Target target;
    std::vector<int> keys;
};
// the game's default "MOH Sharpshooter" controller layout; the keys come from settings.default.toml and settings.toml
std::vector<Action> g_actions = {
    {"move_forward", {Target::StickY, 1}},     {"move_back", {Target::StickY, -1}},
    {"strafe_left", {Target::StickX, -1}},     {"strafe_right", {Target::StickX, 1}},
    {"walk", {Target::Walk, 0}},
    {"fire", {Target::Analog, kRightTrigger}}, {"aim", {Target::Analog, kLeftTrigger}},
    {"jump", {Target::Analog, kY}},            {"crouch", {Target::Analog, kB}},
    {"reload", {Target::Analog, kX}},          {"action", {Target::Analog, kA}},
    {"next_weapon", {Target::Analog, kBlack}}, {"prev_weapon", {Target::Analog, kWhite}},
    {"zoom_in", {Target::Zoom, 1}},            {"zoom_out", {Target::Zoom, -1}},
    {"weapon_primary", {Target::Weapon, 1}},   {"weapon_pistol", {Target::Weapon, 2}},
    {"weapon_special", {Target::Weapon, 3}},   {"weapon_grenade", {Target::Weapon, 4}},
    {"melee", {Target::Button, kRightThumb}},  {"center_view", {Target::Button, kLeftThumb}},
    {"call_hq", {Target::Button, kBack}},      {"pause", {Target::Button, kStart}},
    {"dpad_up", {Target::Button, kDpadUp}},    {"dpad_down", {Target::Button, kDpadDown}},
    {"dpad_left", {Target::Button, kDpadLeft}}, {"dpad_right", {Target::Button, kDpadRight}},
    {"menu_accept", {Target::Analog, kA}},     {"menu_back", {Target::Analog, kB}},
    {"quick_save", {Target::Hotkey, int(Hotkey::QuickSave)}},
    {"quick_load", {Target::Hotkey, int(Hotkey::QuickLoad)}},
};
float g_sensitivity = 1.0f;
float g_zoom_sensitivity = 0.5f;
std::atomic<int> g_walk_percent{50};  // [movement] walk_speed
std::vector<std::vector<int>> g_default_keys;  // by action, from settings.default.toml
std::mutex g_keys_lock;  // the page changes keys on the render thread, Pad reads them on the game's

// key names in the settings file, compared without case
const std::vector<std::pair<std::string, int>>& KeyNames() {
    static const std::vector<std::pair<std::string, int>> names = [] {
        std::vector<std::pair<std::string, int>> n;
        for (char c = 'A'; c <= 'Z'; c++) n.push_back({std::string(1, c), c});
        for (char c = '0'; c <= '9'; c++) n.push_back({std::string(1, c), c});
        for (int i = 1; i <= 12; i++) n.push_back({"F" + std::to_string(i), VK_F1 + i - 1});
        for (int i = 0; i <= 9; i++) n.push_back({"Numpad" + std::to_string(i), VK_NUMPAD0 + i});
        const std::pair<const char*, int> named[] = {
            {"Space", VK_SPACE},          {"Enter", VK_RETURN},        {"Escape", VK_ESCAPE},
            {"Tab", VK_TAB},              {"Backspace", VK_BACK},      {"CapsLock", VK_CAPITAL},
            {"LeftShift", VK_LSHIFT},     {"RightShift", VK_RSHIFT},   {"LeftCtrl", VK_LCONTROL},
            {"RightCtrl", VK_RCONTROL},   {"LeftAlt", VK_LMENU},       {"RightAlt", VK_RMENU},
            {"Up", VK_UP},                {"Down", VK_DOWN},           {"Left", VK_LEFT},
            {"Right", VK_RIGHT},          {"Insert", VK_INSERT},       {"Delete", VK_DELETE},
            {"Home", VK_HOME},            {"End", VK_END},             {"PageUp", VK_PRIOR},
            {"PageDown", VK_NEXT},        {"Minus", VK_OEM_MINUS},     {"Equals", VK_OEM_PLUS},
            {"LeftBracket", VK_OEM_4},    {"RightBracket", VK_OEM_6},  {"Semicolon", VK_OEM_1},
            {"Apostrophe", VK_OEM_7},     {"Comma", VK_OEM_COMMA},     {"Period", VK_OEM_PERIOD},
            {"Slash", VK_OEM_2},          {"Backslash", VK_OEM_5},     {"Grave", VK_OEM_3},
            {"NumpadAdd", VK_ADD},        {"NumpadSubtract", VK_SUBTRACT}, {"NumpadMultiply", VK_MULTIPLY},
            {"NumpadDivide", VK_DIVIDE},  {"NumpadDecimal", VK_DECIMAL},
            {"Mouse1", VK_LBUTTON},       {"Mouse2", VK_RBUTTON},      {"Mouse3", VK_MBUTTON},
            {"Mouse4", VK_XBUTTON1},      {"Mouse5", VK_XBUTTON2},
            {"WheelUp", kWheelUp},        {"WheelDown", kWheelDown},
        };
        for (const auto& [name, code] : named) n.push_back({name, code});
        return n;
    }();
    return names;
}

int KeyCode(const std::string& name) {
    for (const auto& [n, code] : KeyNames())
        if (_stricmp(n.c_str(), name.c_str()) == 0) return code;
    return 0;
}

const char* NameOf(int code) {
    for (const auto& [n, c] : KeyNames())
        if (c == code) return n.c_str();
    return "?";
}

// [controls] and [mouse] of a settings table; what it leaves out keeps its value
void Apply(const toml::table& t, const char* from) {
    if (const toml::table* controls = t["controls"].as_table()) {
        for (Action& a : g_actions) {
            const toml::node* node = controls->get(a.name);
            if (!node) continue;
            std::vector<int> keys;
            auto add = [&](const toml::node& n) {
                std::string name = n.value_or(std::string());
                if (int code = KeyCode(name)) keys.push_back(code);
                else LOGW("kbm: %s: unknown key \"%s\" for %s", from, name.c_str(), a.name);
            };
            if (const toml::array* list = node->as_array()) {
                for (const toml::node& n : *list) add(n);
            } else {
                add(*node);  // a single key without the brackets
            }
            a.keys = std::move(keys);
        }
        for (const auto& [key, node] : *controls) {
            bool known = std::any_of(g_actions.begin(), g_actions.end(),
                                     [&](const Action& a) { return key.str() == a.name; });
            if (!known) LOGW("kbm: %s: unknown control \"%s\"", from, std::string(key.str()).c_str());
        }
    }
    if (auto s = t["mouse"]["sensitivity"].value<double>(); s && *s > 0) g_sensitivity = float(*s);
    if (auto z = t["mouse"]["zoom_sensitivity"].value<double>())
        g_zoom_sensitivity = std::clamp(float(*z), 0.0f, 1.0f);
    else if (auto old = t["mouse"]["zoom_slowdown"].value<double>())  // its earlier name, the other way round
        g_zoom_sensitivity = 1.0f - std::clamp(float(*old), 0.0f, 1.0f);
    if (auto w = t["movement"]["walk_speed"].value<int64_t>()) SetWalkPercent(int(*w));
}

// the defaults, once, before the settings file's keys
void Defaults() {
    static bool done;
    if (done) return;
    done = true;
    try {
        Apply(toml::parse(kDefaultSettings), "settings.default.toml");
        for (const Action& a : g_actions) g_default_keys.push_back(a.keys);
    } catch (const toml::parse_error& e) {
        LOGE("kbm: the built-in default settings do not parse: %s", std::string(e.description()).c_str());
    }
}

// mouse to right stick: mouse counts per second for a full deflection, and the deflection the smallest movement
// gets. The game zeroes any stick axis under 0.25 (0xB6600, docs/input.md), so the smallest movement starts just
// past that.
constexpr double kFullSpeed = 1500.0;
constexpr double kMinDeflection = 0.27;
// mouse speed is measured over at least this long: the game may poll more than once a frame
constexpr double kSampleSeconds = 0.008;
// a wheel notch holds its keys' buttons this long
constexpr double kWheelSeconds = 0.06;

// The movement keys set the left stick so the game's move actions come out at a chosen part of their full value.
// On the ground the game sets the player's move from each action alone, strafe x 0.0918 and forward x 0.0918 or
// back x 0.0667, with no limit on the length (0x62EF1, docs/input.md "Movement"): the speed follows the action
// values linearly, so a diagonal takes 1/sqrt(2) on each axis and walking the walk part.

// one left stick axis through the game's chain to its move action's value, positive right or forward: the float
// (0xB6600) with its 0.25 dead zone, the byte (0x4AF20, y flipped), signed, the action's dead zone of 32 taken off
// and the rest stretched to 128 (0x4B9B0). Full is 128 left and forward but 126 right and back.
int ActionOf(int v, bool y) {
    float f = (float(v) + 0.5f) * (1.0f / 32767.5f);
    if (std::abs(f) < 0.25f) f = 0.0f;
    int s = int((y ? 1.0f - f : f + 1.0f) * 127.5f) - 128;
    int a = s > 0 ? std::max(0, (s - 32) * 128 / 96) : std::min(0, (s + 32) * 128 / 96);  // truncated, as idiv
    return y ? -a : a;
}

// the stick value for part (0..1) of an axis's full value in direction dir (+1 right or forward, -1 left or back):
// the nearest action value a stick can give (a byte step is 1.33 of them), from the middle of its stick range
int16_t StickFor(bool y, int dir, double part) {
    struct Range { int lo = 0, hi = -1; };
    static const auto ranges = [] {  // [axis][action + 128]: the stick values that give it
        static Range r[2][257];
        for (int axis = 0; axis < 2; axis++)
            for (int v = -32768; v <= 32767; v++) {
                Range& e = r[axis][ActionOf(v, axis == 1) + 128];
                if (e.hi < e.lo) e.lo = v;
                e.hi = v;
            }
        return r;
    }();
    const Range* r = ranges[y ? 1 : 0];
    int full = std::abs(ActionOf(dir > 0 ? 32767 : -32768, y));
    double want = full * std::clamp(part, 0.0, 1.0);
    int best = 0;
    for (int a = 1; a <= full; a++) {
        const Range& e = r[dir * a + 128];
        if (e.hi >= e.lo && std::abs(a - want) < std::abs(best - want)) best = a;
    }
    if (!best) return 0;
    const Range& e = r[dir * best + 128];
    return int16_t((e.lo + e.hi) / 2);
}

HWND g_hwnd = nullptr;
std::atomic<bool> g_captured{false};
std::atomic<int32_t> g_dx{0}, g_dy{0};          // for the right stick
std::atomic<int32_t> g_look_dx{0}, g_look_dy{0};  // for the look hooks
std::atomic<int64_t> g_look_taken{0};             // when a look hook last took them, steady clock ticks
// the look hooks own the mouse while they run this often; a gap this long also drops counts gathered meanwhile
constexpr double kLookIdleSeconds = 0.25;
std::atomic<int64_t> g_wheel_up_until{0}, g_wheel_down_until{0};  // steady clock ticks
std::atomic<int32_t> g_wheel{0};  // wheel turned since the zoom last took it, 120 a notch, up positive

int64_t Now() { return std::chrono::steady_clock::now().time_since_epoch().count(); }
double Seconds(int64_t ticks) {
    using Period = std::chrono::steady_clock::period;
    return double(ticks) * Period::num / Period::den;
}

bool Focused() { return g_hwnd && GetForegroundWindow() == g_hwnd; }
bool MouseKey(int key) {
    return key == VK_LBUTTON || key == VK_RBUTTON || key == VK_MBUTTON || key == VK_XBUTTON1 || key == VK_XBUTTON2 ||
           key == kWheelUp || key == kWheelDown;
}
bool Down(int key) {
    if (key == kWheelUp) return Now() < g_wheel_up_until;
    if (key == kWheelDown) return Now() < g_wheel_down_until;
    return (GetAsyncKeyState(key) & 0x8000) != 0;
}

bool g_clip_pending = false;  // the last clip found no client area (window thread)

void Clip() {
    RECT r;
    GetClientRect(g_hwnd, &r);
    MapWindowPoints(g_hwnd, nullptr, reinterpret_cast<POINT*>(&r), 2);
    // an empty client area (the window not sized yet at launch, or minimized) would pin the cursor to one point: the
    // menu pointer stuck in the corner. Tried again with the next mouse input.
    g_clip_pending = r.right <= r.left || r.bottom <= r.top;
    ClipCursor(g_clip_pending ? nullptr : &r);
}

void Capture() {
    if (g_captured.exchange(true)) return;
    Clip();
    ShowCursor(FALSE);
    g_dx = 0;
    g_dy = 0;
    g_look_dx = 0;
    g_look_dy = 0;
}

void Release() {
    if (!g_captured.exchange(false)) return;
    ClipCursor(nullptr);
    ShowCursor(TRUE);
}

int16_t Stick(double counts_per_second) {
    if (counts_per_second == 0) return 0;
    double m = std::min(std::abs(counts_per_second) / kFullSpeed, 1.0);
    double v = (kMinDeflection + (1.0 - kMinDeflection) * m) * 32767.0;
    return int16_t(counts_per_second < 0 ? -v : v);
}

}  // namespace

void Load(const void* table) {
    Defaults();
    Apply(*static_cast<const toml::table*>(table), app::kGame.settings);
}

void Save(void* table) {
    Defaults();
    toml::table controls;
    for (const Action& a : g_actions) {
        toml::array keys;
        for (int k : a.keys) keys.push_back(NameOf(k));
        controls.insert(a.name, std::move(keys));
    }
    auto& t = *static_cast<toml::table*>(table);
    t.insert_or_assign("controls", std::move(controls));
    t.insert_or_assign("mouse", toml::table{{"sensitivity", double(g_sensitivity)},
                                            {"zoom_sensitivity", double(g_zoom_sensitivity)}});
    t.insert_or_assign("movement", toml::table{{"walk_speed", int64_t(g_walk_percent)}});
}

void Init() {
    Defaults();  // no settings file: the load hook did not run
    std::filesystem::path file = app::ExeDir() / app::kGame.settings;
    std::error_code ec;
    if (std::filesystem::exists(file, ec)) return;
    std::ofstream out(file, std::ios::binary);
    out << kDefaultSettings;
    if (out) LOGI("kbm: wrote the default %s", app::kGame.settings);
    else LOGW("kbm: could not write %s", file.string().c_str());
}

float Sensitivity() { return g_sensitivity; }
float ZoomSensitivity() { return g_zoom_sensitivity; }
void SetSensitivity(float v) { g_sensitivity = std::clamp(v, 0.05f, 10.0f); }
void SetZoomSensitivity(float v) { g_zoom_sensitivity = std::clamp(v, 0.0f, 1.0f); }
int WalkPercent() { return g_walk_percent; }
void SetWalkPercent(int percent) { g_walk_percent = std::clamp(percent, 10, 90); }

int ActionCount() { return int(g_actions.size()); }
const char* ActionName(int action) { return g_actions[action].name; }
std::vector<int> Keys(int action) {
    std::lock_guard guard(g_keys_lock);
    return g_actions[action].keys;
}
void SetKeys(int action, std::vector<int> keys) {
    std::lock_guard guard(g_keys_lock);
    g_actions[action].keys = std::move(keys);
}
void ResetKeys() {
    Defaults();
    std::lock_guard guard(g_keys_lock);
    for (size_t i = 0; i < g_actions.size() && i < g_default_keys.size(); i++) g_actions[i].keys = g_default_keys[i];
}
const char* KeyName(int code) { return NameOf(code); }

std::string KeysToml(int action) {
    std::string out = "[";
    for (int k : Keys(action)) out += (out.size() > 1 ? ", \"" : "\"") + std::string(NameOf(k)) + "\"";
    return out + "]";
}

int KeyFromMessage(uint32_t msg, uintptr_t wp, intptr_t lp) {
    switch (msg) {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            int vk = int(wp);
            UINT scan = (UINT(lp) >> 16) & 0xFF;
            bool extended = (lp >> 24) & 1;
            if (vk == VK_SHIFT) vk = int(MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX));
            else if (vk == VK_CONTROL) vk = extended ? VK_RCONTROL : VK_LCONTROL;
            else if (vk == VK_MENU) vk = extended ? VK_RMENU : VK_LMENU;
            return std::strcmp(NameOf(vk), "?") ? vk : 0;
        }
        case WM_LBUTTONDOWN: return VK_LBUTTON;
        case WM_RBUTTONDOWN: return VK_RBUTTON;
        case WM_MBUTTONDOWN: return VK_MBUTTON;
        case WM_XBUTTONDOWN: return GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2;
        case WM_MOUSEWHEEL: return GET_WHEEL_DELTA_WPARAM(wp) > 0 ? kWheelUp : kWheelDown;
    }
    return 0;
}

void Window(void* hwnd) {
    g_hwnd = static_cast<HWND>(hwnd);
    RAWINPUTDEVICE mouse{};
    mouse.usUsagePage = 0x01;  // generic desktop
    mouse.usUsage = 0x02;      // mouse
    mouse.hwndTarget = g_hwnd;
    if (!RegisterRawInputDevices(&mouse, 1, sizeof(mouse))) LOGW("kbm: raw mouse input unavailable (%lu)", GetLastError());
    LOGI("kbm: keyboard and mouse on controller port 1");
}

bool Message(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result) {
    if (pcmenu::Message(msg, wp, lp)) {  // a key for a binding on the PC options page
        *result = 0;
        return true;
    }
    menumouse::Message(msg, wp, lp, g_captured);  // the pointer in menus: clicks, the wheel, keys
    if (g_clip_pending && g_captured && (msg == WM_INPUT || msg == WM_MOUSEMOVE)) Clip();
    switch (msg) {
        case WM_INPUT: {
            RAWINPUT raw;
            UINT size = sizeof(raw);
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &raw, &size, sizeof(RAWINPUTHEADER)) != UINT(-1) &&
                raw.header.dwType == RIM_TYPEMOUSE && g_captured) {
                const RAWMOUSE& m = raw.data.mouse;
                if (!(m.usFlags & MOUSE_MOVE_ABSOLUTE)) {
                    g_dx += m.lLastX;
                    g_dy += m.lLastY;
                    g_look_dx += m.lLastX;
                    g_look_dy += m.lLastY;
                }
                if (m.usButtonFlags & RI_MOUSE_WHEEL) {
                    int64_t until = Now() + int64_t(kWheelSeconds / Seconds(1));
                    (int16_t(m.usButtonData) > 0 ? g_wheel_up_until : g_wheel_down_until) = until;
                    g_wheel += int16_t(m.usButtonData);
                }
            }
            break;  // the host's DefWindowProc frees the input
        }
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) Release();
            else if (!HIWORD(wp)) Capture();  // not while minimized
            break;
        case WM_LBUTTONDOWN:
            if (!g_captured) Capture();
            break;
        case WM_SIZE:
        case WM_MOVE:
            if (g_captured) Clip();
            break;
        case WM_DESTROY:
            Release();
            break;
    }
    (void)hwnd;
    return false;  // the host handles every message as well
}

namespace {

void KeyboardPad(int port, input::Pad& pad) {
    if (port != 0) return;
    pad.connected = true;  // a controller is always there for the keyboard
    if (!Focused()) return;

    int x = 0, y = 0;
    bool walk = false;
    // in a menu the mouse is the pointer (menu_mouse.cpp): its buttons and wheel press nothing, nor does it move the
    // right stick
    bool pointer = menumouse::Active();
    auto down = [pointer](int key) { return !(pointer && MouseKey(key)) && Down(key); };
    // in the front end the pause key goes back (B), as Backspace does: Start selects there. In play and on the pause
    // screen it stays Start
    bool front_end = menumouse::FrontEnd();
    std::unique_lock keys_guard(g_keys_lock);
    for (const Action& a : g_actions) {
        if (!std::any_of(a.keys.begin(), a.keys.end(), down)) continue;
        switch (a.target.kind) {
            case Target::Button:
                if (front_end && a.target.value == kStart) pad.analog[kB] = 0xFF;
                else pad.buttons |= uint16_t(a.target.value);
                break;
            case Target::Analog: pad.analog[a.target.value] = 0xFF; break;
            case Target::StickX: x += a.target.value; break;
            case Target::StickY: y += a.target.value; break;
            case Target::Zoom: break;  // TakeZoomSteps
            case Target::Weapon: break;  // TakeWeaponCategory
            case Target::Walk: walk = true; break;
            case Target::Hotkey: break;  // HotkeyDown
        }
    }
    keys_guard.unlock();
    x = std::clamp(x, -1, 1);
    y = std::clamp(y, -1, 1);
    // each axis's part of full: a diagonal moves as fast as one key (within about 1%), walking at walk_speed of it
    double part = (walk ? g_walk_percent / 100.0 : 1.0) / (x && y ? std::sqrt(2.0) : 1.0);
    if (x) pad.lx = StickFor(false, x, part);
    if (y) pad.ly = StickFor(true, y, part);

    // mouse speed over the last sample, held between samples
    static std::mutex lock;
    static int64_t last = Now();
    static int16_t rx = 0, ry = 0;
    {
        std::lock_guard guard(lock);
        int64_t now = Now();
        double dt = Seconds(now - last);
        if (dt >= kSampleSeconds) {
            double dx = g_dx.exchange(0), dy = g_dy.exchange(0);
            bool look = Seconds(now - g_look_taken) < kLookIdleSeconds;  // in play the hooks turn the player instead
            rx = g_captured && !look && !pointer ? Stick(dx / dt) : 0;
            ry = g_captured && !look && !pointer ? Stick(-dy / dt) : 0;  // mouse y grows down, the stick's up
            last = now;
        }
        if (rx) pad.rx = rx;
        if (ry) pad.ry = ry;
    }
}

}  // namespace

void Pad(int port, input::Pad& pad) {
    KeyboardPad(port, pad);
    pcmenu::Pad(port, pad);  // the PC options entry and page take the menu buttons they use
}

bool TakeLook(int32_t& dx, int32_t& dy) {
    int64_t now = Now(), last = g_look_taken.exchange(now);
    dx = g_look_dx.exchange(0);
    dy = g_look_dy.exchange(0);
    if (!g_captured || !Focused() || Seconds(now - last) >= kLookIdleSeconds) dx = dy = 0;  // paused or in a menu meanwhile
    return dx || dy;
}

int TakeZoomSteps() {
    static int64_t last = 0;
    static int32_t rest = 0;           // part of a notch
    static std::vector<int> was_down;  // the zoom actions' keys down at the last call, not the wheel
    int64_t now = Now();
    bool live = g_captured && Focused() && Seconds(now - last) < kLookIdleSeconds;  // not after a pause or a menu
    last = now;
    int32_t wheel = g_wheel.exchange(0);
    rest = live ? rest + wheel : 0;
    int notches = rest / 120;
    rest -= notches * 120;
    int steps = 0;
    std::vector<int> down;
    std::lock_guard guard(g_keys_lock);
    for (const Action& a : g_actions) {
        if (a.target.kind != Target::Zoom) continue;
        for (int k : a.keys) {
            if (k == kWheelUp) steps += a.target.value * std::max(notches, 0);
            else if (k == kWheelDown) steps += a.target.value * std::max(-notches, 0);
            else if (Down(k)) {
                down.push_back(k);
                if (std::find(was_down.begin(), was_down.end(), k) == was_down.end()) steps += a.target.value;
            }
        }
    }
    was_down = std::move(down);
    return live ? steps : 0;
}

bool HotkeyDown(Hotkey which) {
    if (!Focused()) return false;
    std::lock_guard guard(g_keys_lock);
    for (const Action& a : g_actions)
        if (a.target.kind == Target::Hotkey && a.target.value == int(which) &&
            std::any_of(a.keys.begin(), a.keys.end(), Down))
            return true;
    return false;
}

int TakeWeaponCategory() {
    static int64_t last = 0;
    static std::vector<int> was_down;  // the weapon actions' keys down at the last call
    int64_t now = Now();
    bool live = g_captured && Focused() && Seconds(now - last) < kLookIdleSeconds;  // not after a pause or a menu
    last = now;
    int category = 0;
    std::vector<int> down;
    std::lock_guard guard(g_keys_lock);
    for (const Action& a : g_actions) {
        if (a.target.kind != Target::Weapon) continue;
        for (int k : a.keys) {
            if (k == kWheelUp || k == kWheelDown || !Down(k)) continue;  // the wheel steps zoom and weapons
            down.push_back(k);
            if (std::find(was_down.begin(), was_down.end(), k) == was_down.end()) category = a.target.value;
        }
    }
    was_down = std::move(down);
    return live ? category : 0;
}

}  // namespace kbm
