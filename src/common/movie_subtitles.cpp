// Subtitles over the game's movies (movie_subtitles.h).
#include "movie_subtitles.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include <imgui.h>

#include "app/app.h"
#include "core/log.h"
#include "pc_menu.h"
#include "subtitles.h"

namespace moviesubs {

bool g_enabled = false;

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

struct Cue {
    double from, to;  // seconds from the movie's start
    std::string text;  // UTF-8, lines split by '\n'
};

std::mutex g_mutex;
bool g_playing = false;
std::vector<Cue> g_cues;
Clock::time_point g_start;

fs::path MovieDir() {
    std::error_code ec;
    fs::path p = app::ExeDir();
    for (int i = 0; i <= 5 && !p.empty(); i++, p = p.parent_path()) {
        if (fs::is_directory(p / "resources", ec)) return p / "resources" / "subtitles" / "movies";
        if (p == p.parent_path()) break;
    }
    return {};
}

// "00:01:02,500" (or with '.') to seconds; false when it isn't one
bool Time(const std::string& s, double& out) {
    int h = 0, m = 0, sec = 0, ms = 0;
    char sep = 0;
    if (std::sscanf(s.c_str(), " %d:%d:%d%c%d", &h, &m, &sec, &sep, &ms) != 5 || (sep != ',' && sep != '.')) return false;
    out = h * 3600.0 + m * 60.0 + sec + ms / 1000.0;
    return true;
}

// formatting tags (<i>, <b>, <font ...>) dropped: the text is drawn plain
std::string Plain(const std::string& s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '<') {
            size_t end = s.find('>', i);
            if (end != std::string::npos) { i = end; continue; }
        }
        out += s[i];
    }
    return out;
}

// SubRip: blocks split by blank lines; an optional number, "from --> to", then the text lines
std::vector<Cue> Parse(std::istream& in) {
    std::vector<Cue> cues;
    std::string line;
    Cue cue{};
    bool timed = false;
    bool first = true;
    auto flush = [&] {
        if (timed && !cue.text.empty() && cue.to > cue.from) cues.push_back(cue);
        cue = {};
        timed = false;
    };
    while (std::getline(in, line)) {
        if (first && line.size() >= 3 && line.compare(0, 3, "\xEF\xBB\xBF") == 0) line.erase(0, 3);
        first = false;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.find_first_not_of(" \t") == std::string::npos) {
            flush();
            continue;
        }
        size_t arrow = line.find("-->");
        if (!timed && arrow != std::string::npos) {
            timed = Time(line.substr(0, arrow), cue.from) && Time(line.substr(arrow + 3), cue.to);
            continue;
        }
        if (!timed) continue;  // the block's number
        if (!cue.text.empty()) cue.text += '\n';
        cue.text += Plain(line);
    }
    flush();
    std::sort(cues.begin(), cues.end(), [](const Cue& a, const Cue& b) { return a.from < b.from; });
    return cues;
}

// words wrapped to width; explicit line breaks kept
std::vector<std::string> Wrap(ImFont* font, float size, const std::string& text, float width) {
    std::vector<std::string> lines;
    std::istringstream in(text);
    std::string para;
    while (std::getline(in, para)) {
        std::string line;
        std::istringstream words(para);
        std::string word;
        while (words >> word) {
            std::string tried = line.empty() ? word : line + " " + word;
            if (!line.empty() && font->CalcTextSizeA(size, FLT_MAX, 0, tried.c_str()).x > width) {
                lines.push_back(line);
                line = word;
            } else {
                line = tried;
            }
        }
        if (!line.empty()) lines.push_back(line);
    }
    return lines;
}

}  // namespace

void Opened(uint8_t* base, uint32_t path) {
    std::string name;
    if (path) {
        const char* s = reinterpret_cast<const char*>(base + path);
        const char* slash = std::max(std::strrchr(s, '\\'), std::strrchr(s, '/'));
        name = slash ? slash + 1 : s;
        size_t dot = name.rfind('.');
        if (dot != std::string::npos) name.resize(dot);
        for (char& c : name) c = char(std::tolower(static_cast<unsigned char>(c)));
        if (name == "none") name.clear();  // skip_intros: a name that doesn't exist, nothing plays
    }
    std::vector<Cue> cues;
    fs::path dir = MovieDir();
    fs::path file = dir.empty() ? fs::path() : dir / (name + ".srt");
    std::error_code ec;
    if (!name.empty() && !file.empty() && fs::exists(file, ec)) {
        std::ifstream in(file, std::ios::binary);
        cues = Parse(in);
        LOGR("movie subtitles: %s, %zu lines from %s", name.c_str(), cues.size(), file.string().c_str());
    } else if (!name.empty()) {
        LOGR("movie subtitles: %s, none (no resources\\subtitles\\movies\\%s.srt)", name.c_str(), name.c_str());
    }
    std::lock_guard lock(g_mutex);
    g_cues = std::move(cues);
    g_start = Clock::now();
    g_playing = true;
}

void Closed() {
    std::lock_guard lock(g_mutex);
    g_playing = false;
    g_cues.clear();
}

// drawn on ImGui's background list, over the movie's picture (4:3 in the window's middle), near its bottom
void Ui() {
    std::lock_guard lock(g_mutex);
    if (!g_playing || !g_enabled || !subtitles::g_enabled) return;
    ImVec2 d = ImGui::GetIO().DisplaySize;
    if (d.x <= 0 || d.y <= 0) return;
    double t = std::chrono::duration<double>(Clock::now() - g_start).count();
    float k = std::max(d.y / 1080.0f, 0.6f);
    ImFont* font = pcmenu::Font();
    ImDrawList* dl = ImGui::GetBackgroundDrawList();
    std::string text;
    for (const Cue& c : g_cues) {
        if (c.from > t) break;
        if (t >= c.to) continue;
        if (!text.empty()) text += '\n';
        text += c.text;
    }
    if (text.empty()) return;
    float pic_w = std::min(d.x, d.y * 4.0f / 3.0f), pic_x = (d.x - pic_w) / 2;
    float size = 36.0f * k, pad_x = 10.0f * k, pad_y = 3.0f * k, gap = 2.0f * k;
    std::vector<std::string> lines = Wrap(font, size, text, pic_w * 0.86f - 2 * pad_x);
    float line_h = size + 2 * pad_y;
    float y = d.y - d.y * 0.07f - lines.size() * (line_h + gap);
    for (const std::string& line : lines) {
        ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0, line.c_str());
        float x = pic_x + (pic_w - ts.x) / 2;
        dl->AddRectFilled({x - pad_x, y}, {x + ts.x + pad_x, y + line_h}, IM_COL32(0, 0, 0, 170), 4 * k);
        dl->AddText(font, size, {x, y + pad_y}, IM_COL32(255, 255, 255, 255), line.c_str());
        y += line_h + gap;
    }
}

}  // namespace moviesubs
