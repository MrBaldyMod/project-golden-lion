#include "fps_display.h"

#include <algorithm>
#include <cstdio>

#include <imgui.h>

#include "level_stats.h"
#include "pc_menu.h"

namespace fpsdisplay {

bool g_enabled = false;
bool g_top_right = false;

namespace {
float g_end = 0;  // where the box ends, in either corner; 0 when it is not there
}

// drawn on ImGui's background list: over the game's picture, under the PC options page and the dev overlay
void Ui(double fps) {
    g_end = 0;
    if (!g_enabled) return;
    ImVec2 d = ImGui::GetIO().DisplaySize;
    if (d.x <= 0 || d.y <= 0) return;
    float k = std::max(d.y / 1080.0f, 0.75f);  // the same share of the window at any height
    float size = 22.0f * k, pad = 7.0f * k, margin = 10.0f * k;
    char text[64];
    if (fps > 0) std::snprintf(text, sizeof(text), "%.0f FPS  %.1f ms", fps, 1000.0 / fps);
    else std::snprintf(text, sizeof(text), "-- FPS");
    ImFont* font = pcmenu::Font();
    ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0, text);
    float w = ts.x + 2 * pad, h = ts.y + 2 * pad;
    ImVec2 a{g_top_right ? d.x - margin - w : margin, margin};
    ImVec2 b{a.x + w, a.y + h};
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    dl->AddRectFilled(a, b, IM_COL32(0, 0, 0, 150), 4.0f * k);
    ImU32 color = fps >= 55 ? IM_COL32(150, 230, 120, 255) : fps >= 30 ? IM_COL32(240, 210, 100, 255)
                                                                       : IM_COL32(240, 110, 90, 255);
    dl->AddText(font, size, {a.x + pad, a.y + pad}, color, text);
    g_end = b.y;
}

float End() { return g_end; }

float Bottom() { return g_top_right ? 0 : std::max(g_end, levelstats::Bottom()); }

}  // namespace fpsdisplay
