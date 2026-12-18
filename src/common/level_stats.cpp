// The level stats display (level_stats.h).
#include "level_stats.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>

#include <imgui.h>

#include "fps_display.h"
#include "kernel/kernel.h"
#include "pc_menu.h"
#include "widescreen.h"

namespace levelstats {

bool g_enabled = false;

namespace {

// the shell (0x2FA430): +4 the mission (7 has no rating), +0x10 the level's enemy count (a byte, from the level
// resource's +0x25C at load, 0x43DA2), +0x130 enemies killed this level (0x79870, UpdatePlayerStats stat 3)
constexpr uint32_t kShell = 0x2FA430;
constexpr uint32_t kMission = kShell + 4, kEnemyCount = kShell + 0x10, kKills = kShell + 0x130;
constexpr uint32_t kNoRatingMission = 7;
// the player: its script object +0x3E0, whose game object (+0xC, a BSGO_Player) keeps the script's data at +0x10,
// the health first: what the game reads as the level's finishing health (0x5D95E)
constexpr uint32_t kPlayers = 0x2FC188 + 8, kPlayerCount = 0x147C94;
constexpr uint32_t kScript = 0x3E0, kGameObject = 0xC, kHealth = 0x10;
constexpr uint32_t kGetScriptDataPlus10 = 0xC310418D;  // the game object's GetScriptData (vtable +4): lea eax,[ecx+0x10]; ret
// the rating's thresholds (0x1379F0, 0x1379EC)
constexpr float kKillsForStar = 95.0f, kHealthForStar = 75.0f;

std::atomic<int32_t> g_health{-1};  // -1: no player
std::atomic<uint32_t> g_kills{0}, g_count{0};  // count 0: no rating in this level
float g_bottom = 0;

uint32_t U(uint32_t va) { return kernel::R32(va); }

}  // namespace

void Frame() {
    if (!g_enabled) return;
    int32_t health = -1;
    if (U(kPlayerCount) >= 1) {
        uint32_t player = U(kPlayers);
        uint32_t script = player ? U(player + kScript) : 0;
        uint32_t object = script ? U(script + kGameObject) : 0;
        uint32_t vtable = object ? U(object) : 0;
        uint32_t get = vtable ? U(vtable + 4) : 0;
        if (get && U(get) == kGetScriptDataPlus10) health = int32_t(U(object + kHealth));
    }
    g_health.store(health, std::memory_order_relaxed);
    g_kills.store(U(kKills), std::memory_order_relaxed);
    g_count.store(U(kMission) == kNoRatingMission ? 0 : kernel::G<uint8_t>(kEnemyCount), std::memory_order_relaxed);
}

void Ui(float top) {
    g_bottom = 0;
    if (!g_enabled || !widescreen::InPlay()) return;
    int32_t health = g_health.load(std::memory_order_relaxed);
    if (health < 0) return;
    uint32_t kills = g_kills.load(std::memory_order_relaxed), count = g_count.load(std::memory_order_relaxed);
    ImVec2 d = ImGui::GetIO().DisplaySize;
    if (d.x <= 0 || d.y <= 0) return;
    float k = std::max(d.y / 1080.0f, 0.75f);  // as the FPS counter
    float size = 22.0f * k, pad = 7.0f * k, margin = 10.0f * k, gap = 6.0f * k;

    const ImU32 kLabel = IM_COL32(210, 210, 210, 255), kMet = IM_COL32(150, 230, 120, 255),
                kShort = IM_COL32(240, 110, 90, 255), kPlain = IM_COL32(235, 235, 235, 255);
    struct Part {
        char text[48];
        ImU32 colour;
    } parts[4];
    int n = 0;
    auto add = [&](ImU32 colour) -> char* {
        parts[n].colour = colour;
        return parts[n++].text;
    };
    std::snprintf(add(kLabel), sizeof(Part::text), "Health ");
    std::snprintf(add(count && health >= kHealthForStar ? kMet : count ? kShort : kPlain), sizeof(Part::text), "%d%%",
                  int(health));
    if (count) {
        // as the game: a share of the level's fixed count, at most 100; shown rounded down, so 95% is a star
        float percent = std::min(100.0f * float(kills) / float(count), 100.0f);
        std::snprintf(add(kLabel), sizeof(Part::text), "   Enemies ");
        std::snprintf(add(percent >= kKillsForStar ? kMet : kPlain), sizeof(Part::text), "%d%% (%u/%u)",
                      int(std::floor(percent)), kills, count);
    }

    ImFont* font = pcmenu::Font();
    float w = 0, h = 0;
    for (int i = 0; i < n; i++) {
        ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0, parts[i].text);
        w += ts.x;
        h = std::max(h, ts.y);
    }
    w += 2 * pad;
    h += 2 * pad;
    bool right = fpsdisplay::g_top_right;
    ImVec2 a{right ? d.x - margin - w : margin, top > 0 ? top + gap : margin};
    ImVec2 b{a.x + w, a.y + h};
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    dl->AddRectFilled(a, b, IM_COL32(0, 0, 0, 150), 4.0f * k);
    float x = a.x + pad;
    for (int i = 0; i < n; i++) {
        dl->AddText(font, size, {x, a.y + pad}, parts[i].colour, parts[i].text);
        x += font->CalcTextSizeA(size, FLT_MAX, 0, parts[i].text).x;
    }
    g_bottom = b.y;
}

float Bottom() { return g_bottom; }

}  // namespace levelstats
