// Keyboard and mouse as a virtual controller on port 1, merged with a real controller there if one is plugged in.
// The keys are read while the game window has focus. The mouse, from raw input while the cursor is captured (on focus
// or a click in the window; Alt+Tab releases it), turns the player through the look hooks (mouse_look.cpp) in play,
// and moves the right stick elsewhere.
#include "kbm.h"

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <mutex>

#include "core/log.h"

namespace kbm {

namespace {

// buttons bits as input::Pad holds them
constexpr uint16_t kDpadUp = 1 << 0, kDpadDown = 1 << 1, kDpadLeft = 1 << 2, kDpadRight = 1 << 3;
constexpr uint16_t kStart = 1 << 4, kBack = 1 << 5, kLeftThumb = 1 << 6, kRightThumb = 1 << 7;
// analog[] indices
enum Analog { kA, kB, kX, kY, kBlack, kWhite, kLeftTrigger, kRightTrigger };

// Default keys, until bindings are configurable. Menus: arrows, Enter, Backspace; Esc is Start (pause).
struct Digital {
    int vk;
    uint16_t bit;
};
constexpr Digital kDigital[] = {
    {VK_UP, kDpadUp},    {VK_DOWN, kDpadDown}, {VK_LEFT, kDpadLeft}, {VK_RIGHT, kDpadRight},
    {VK_ESCAPE, kStart}, {VK_TAB, kBack},      {VK_LSHIFT, kLeftThumb}, {'V', kRightThumb},
};
struct Button {
    int vk;
    Analog index;
};
constexpr Button kButtons[] = {
    {VK_RETURN, kA}, {VK_SPACE, kA},     {VK_BACK, kB},       {VK_LCONTROL, kB}, {'C', kB},
    {'R', kX},       {'Q', kY},          {'F', kBlack},       {'E', kWhite},
    {VK_RBUTTON, kLeftTrigger},          {VK_LBUTTON, kRightTrigger},
};
// left stick
constexpr int kMoveUp = 'W', kMoveDown = 'S', kMoveLeft = 'A', kMoveRight = 'D';

// mouse to right stick: mouse counts per second for a full deflection, and the deflection the smallest movement
// gets. The game zeroes any stick axis under 0.25 (0xB6600, docs/input.md), so the smallest movement starts just
// past that.
constexpr double kFullSpeed = 1500.0;
constexpr double kMinDeflection = 0.27;
// mouse speed is measured over at least this long: the game may poll more than once a frame
constexpr double kSampleSeconds = 0.008;
// a wheel notch holds Y this long (weapon switch)
constexpr double kWheelSeconds = 0.06;

HWND g_hwnd = nullptr;
std::atomic<bool> g_captured{false};
std::atomic<int32_t> g_dx{0}, g_dy{0};          // for the right stick
std::atomic<int32_t> g_look_dx{0}, g_look_dy{0};  // for the look hooks
std::atomic<int64_t> g_look_taken{0};             // when a look hook last took them, steady clock ticks
// the look hooks own the mouse while they run this often; a gap this long also drops counts gathered meanwhile
constexpr double kLookIdleSeconds = 0.25;
std::atomic<int64_t> g_wheel_until{0};  // steady clock ticks

int64_t Now() { return std::chrono::steady_clock::now().time_since_epoch().count(); }
double Seconds(int64_t ticks) {
    using Period = std::chrono::steady_clock::period;
    return double(ticks) * Period::num / Period::den;
}

bool Focused() { return g_hwnd && GetForegroundWindow() == g_hwnd; }
bool Down(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

void Clip() {
    RECT r;
    GetClientRect(g_hwnd, &r);
    MapWindowPoints(g_hwnd, nullptr, reinterpret_cast<POINT*>(&r), 2);
    ClipCursor(&r);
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

void Window(void* hwnd) {
    g_hwnd = static_cast<HWND>(hwnd);
    RAWINPUTDEVICE mouse{};
    mouse.usUsagePage = 0x01;  // generic desktop
    mouse.usUsage = 0x02;      // mouse
    mouse.hwndTarget = g_hwnd;
    if (!RegisterRawInputDevices(&mouse, 1, sizeof(mouse))) LOGW("kbm: raw mouse input unavailable (%lu)", GetLastError());
    LOGI("kbm: keyboard and mouse on controller port 1");
}

bool Message(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t*) {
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
                if (m.usButtonFlags & RI_MOUSE_WHEEL)
                    g_wheel_until = Now() + int64_t(kWheelSeconds / Seconds(1));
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

void Pad(int port, input::Pad& pad) {
    if (port != 0) return;
    pad.connected = true;  // a controller is always there for the keyboard
    if (!Focused()) return;

    for (const Digital& d : kDigital)
        if (Down(d.vk)) pad.buttons |= d.bit;
    for (const Button& b : kButtons)
        if (Down(b.vk)) pad.analog[b.index] = 0xFF;
    if (Now() < g_wheel_until) pad.analog[kY] = 0xFF;

    int x = (Down(kMoveRight) ? 1 : 0) - (Down(kMoveLeft) ? 1 : 0);
    int y = (Down(kMoveUp) ? 1 : 0) - (Down(kMoveDown) ? 1 : 0);
    if (x) pad.lx = int16_t(x * 32767);
    if (y) pad.ly = int16_t(y * 32767);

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
            rx = g_captured && !look ? Stick(dx / dt) : 0;
            ry = g_captured && !look ? Stick(-dy / dt) : 0;  // mouse y grows downwards, the stick's upwards
            last = now;
        }
        if (rx) pad.rx = rx;
        if (ry) pad.ry = ry;
    }
}

bool TakeLook(int32_t& dx, int32_t& dy) {
    int64_t now = Now(), last = g_look_taken.exchange(now);
    dx = g_look_dx.exchange(0);
    dy = g_look_dy.exchange(0);
    if (!g_captured || !Focused() || Seconds(now - last) >= kLookIdleSeconds) dx = dy = 0;  // paused or in a menu meanwhile
    return dx || dy;
}

}  // namespace kbm
