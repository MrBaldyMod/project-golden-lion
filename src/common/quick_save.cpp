// Quick save and load (docs/quick_save.md). A save is a snapshot of the whole emulated machine (the SDK's
// app/snapshot.h): guest memory holds the level, the player's position, view, health and ammo, the enemies, doors,
// broken glass and pickups, the scripts and their timers; the SDK's parts add the kernel's objects, the sound voices
// and the Direct3D device. Our own hooks' host state that goes with guest memory (decals, blood) is the game's part
// (SaveHost, RestoreHost).
//
// Saves and loads happen at the entry of the gameplay frame (0xA8230, called once a frame from the boot function's
// level loop at 0xA9103), where the host call chain is the same every frame. Not on the pause screen or while the PC
// options page is up: the keys could be meant for a binding there.
#include "quick_save.h"

#include <algorithm>
#include <chrono>
#include <cfloat>
#include <mutex>
#include <string>
#include <vector>

#include <imgui.h>

#include "app/snapshot.h"
#include "blood.h"
#include "corpses.h"
#include "core/log.h"
#include "core/snapshot.h"
#include "decals.h"
#include "kbm.h"
#include "kernel/kernel.h"
#include "gunfire.h"
#include "pc_menu.h"
#include "widescreen.h"

namespace quicksave {

namespace {

using Clock = std::chrono::steady_clock;
constexpr double kShowSeconds = 2.0;
constexpr uint32_t kPaused = 0x2FA370 + 0x6C;  // byte: the game is paused (0x70B70)
constexpr uint32_t kHostVersion = 3;           // the layout of SaveHost's bytes


std::mutex g_message_lock;
std::string g_message;
Clock::time_point g_message_at;

void Show(const char* text) {
    LOGR("quick save: %s", text);
    std::lock_guard<std::mutex> lock(g_message_lock);
    g_message = text;
    g_message_at = Clock::now();
}

const char* Explain(snapshot::Result r, bool load) {
    switch (r) {
        case snapshot::Result::Done: return load ? "Quick loaded" : "Quick saved";
        case snapshot::Result::Busy: return load ? "Quick load failed: the game is busy" : "Quick save failed: the game is busy";
        case snapshot::Result::Missing: return "No quick save yet";
        case snapshot::Result::Elsewhere: return "Quick save is from another version of the game";
        case snapshot::Result::Mismatch: return "Quick save does not fit this run, see logs\\mohf.log";
        case snapshot::Result::NotYet: return "Quick load failed: the game stays busy, try again";
    }
    return "";
}

// our hooks' host state, written and read in the same order
std::vector<uint8_t> SaveHost() {
    snapshot::Writer w;
    w.Pod(kHostVersion);
    decals::SaveState(w);
    blood::SaveState(w);
    corpses::SaveState(w);
    return std::move(w.out);
}

// the other guest threads' stacks come back with the save (app/snapshot.cpp, Kept), so what they keep there (the
// XDK's timeSetEvent table on its thread's stack, 0xD8050 / [0x3F2A84], due times in guest clock units) matches the
// guest clocks put back: clock_moved_ns is not needed
void RestoreHost(const std::vector<uint8_t>& bytes, int64_t) {
    gunfire::Reset();  // AEMS instance ids go back to the save's: the kept gunshots' ids mean nothing now
    snapshot::Reader r(bytes.data(), bytes.size());
    if (r.Pod<uint32_t>() != kHostVersion) {
        LOGR("quick save: the hooks' state is from another build, left as it is");
        return;
    }
    decals::RestoreState(r);
    blood::RestoreState(r);
    corpses::RestoreState(r);
    if (!r.ok) LOGR("quick save: the hooks' state is damaged");
}

}  // namespace

void Frame(X86Context& ctx, const void* site) {
    static const bool registered = (snapshot::SetGameState({SaveHost, RestoreHost}), true);
    (void)registered;
    static bool save_held = false, load_held = false;
    bool save_now = kbm::HotkeyDown(kbm::Hotkey::QuickSave);
    bool load_now = kbm::HotkeyDown(kbm::Hotkey::QuickLoad);
    bool save = save_now && !save_held, load = load_now && !load_held;
    save_held = save_now;
    load_held = load_now;
    if (::kernel::G<uint8_t>(kPaused) || pcmenu::Overlay()) save = load = false;
    // a load waits, a frame at a time, until the game's other threads are parked where they were at the save
    constexpr double kWaitSeconds = 5;
    static bool pending = false;
    static Clock::time_point pending_since;
    if (load && !pending) {
        pending = true;
        pending_since = Clock::now();
    }
    if (save) {
        Show(Explain(snapshot::Save(ctx, site), false));
    } else if (pending) {
        snapshot::Result r = snapshot::Load(ctx, site);
        if (r != snapshot::Result::NotYet ||
            std::chrono::duration<double>(Clock::now() - pending_since).count() > kWaitSeconds) {
            pending = false;
            Show(Explain(r, true));
        }
    }
}

void Ui() {
    std::string text;
    double age;
    {
        std::lock_guard<std::mutex> lock(g_message_lock);
        if (g_message.empty()) return;
        age = std::chrono::duration<double>(Clock::now() - g_message_at).count();
        if (age > kShowSeconds) return;
        text = g_message;
    }
    // top centre of the game's picture, fading out
    ImVec2 window = ImGui::GetIO().DisplaySize;
    widescreen::Rect pic = widescreen::Picture(window.x, window.y);
    ImFont* font = pcmenu::Font();
    float size = std::max(16.0f, pic.h / 24.0f);
    ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str());
    ImVec2 at(pic.x + (pic.w - extent.x) / 2, pic.y + size * 1.5f);
    int alpha = int(255 * std::clamp((kShowSeconds - age) / 0.5, 0.0, 1.0));
    ImDrawList* draw = ImGui::GetForegroundDrawList();
    draw->AddText(font, size, ImVec2(at.x + 2, at.y + 2), IM_COL32(0, 0, 0, alpha * 200 / 255), text.c_str());
    draw->AddText(font, size, at, IM_COL32(255, 255, 255, alpha * 230 / 255), text.c_str());
}

}  // namespace quicksave
