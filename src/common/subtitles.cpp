// English subtitles for lines spoken in English (subtitles.h, docs/subtitles.md).
#include "subtitles.h"

#include <toml++/toml.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>
#include <unordered_map>

#include "app/app.h"
#include "core/log.h"
#include "cpu/x86_context.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "pc_menu.h"

#if MOHF_DEV
#define DEV_LOG(...) LOGR(__VA_ARGS__)
#else
#define DEV_LOG(...) ((void)0)
#endif

namespace subtitles {

bool g_enabled = false;

namespace {

namespace fs = std::filesystem;
using ::kernel::R32;

// user data chunks as the game's callback (0x7FCB0) reads them: tag, size (header included)
constexpr uint32_t kSpil = 0x5350494C;  // "LIPS" on disk: lip sync data, the whole block
constexpr uint32_t kLums = 0x4C554D53;  // "SMUL" on disk: subtitles, count +8, optional +0xC, colour +0x10,
                                        // string offsets +0x14 (from +0x28)
constexpr uint32_t kLsyn = 0x4E59534C;  // "LSYN" on disk: the speaker's face
constexpr uint32_t kTbus = 0x54425553;  // "SUBT" on disk: one subtitle line

constexpr uint32_t kShell = 0x2FA430;         // the shell; +0x18EC the language (0x7ACC0)
constexpr uint32_t kLanguage = 0x18EC;
constexpr uint32_t kOptions = 0x2FA648;       // shell +0x218: bit 0 = Subtitles on (the game's Options)
constexpr uint32_t kColours = 0x147CF4;       // the subtitle colours, 4 dwords
constexpr uint32_t kDisplaySubtitle = 0x852D0;  // (text, float seconds, colour), cdecl; copies the text
constexpr size_t kMaxText = 480;              // its line pool: 20 lines of about 25 characters

constexpr int kSpanish = 1, kItalian = 2;

bool g_loaded = false;
std::unordered_map<uint32_t, std::string> g_lines;  // key -> text in the game's 8-bit codepage (Latin-1)
uint32_t g_text = 0;                                // guest buffer for the text being handed over

uint32_t Fnv1a(const std::string& s, uint32_t h = 0x811C9DC5u) {
    for (unsigned char c : s) h = (h ^ c) * 0x01000193u;
    return h;
}

// UTF-8 from the file to Latin-1 for the game's font; anything else becomes '?'
std::string ToLatin1(std::string_view s) {
    std::string out;
    for (size_t i = 0; i < s.size(); i++) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            out += char(c);
        } else if ((c & 0xE0) == 0xC0 && i + 1 < s.size()) {
            uint32_t cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(s[++i]) & 0x3F);
            out += cp < 0x100 ? char(cp) : '?';
        } else {
            while (i + 1 < s.size() && (static_cast<unsigned char>(s[i + 1]) & 0xC0) == 0x80) i++;
            out += '?';
        }
    }
    return out;
}

fs::path ResourceDir() {
    std::error_code ec;
    fs::path p = app::ExeDir();
    for (int i = 0; i <= 5 && !p.empty(); i++, p = p.parent_path()) {
        if (fs::is_directory(p / "resources", ec)) return p / "resources";
        if (p == p.parent_path()) break;
    }
    return {};
}

void Load() {
    g_loaded = true;
    fs::path dir = ResourceDir();
    fs::path path = dir / "subtitles.toml";
    std::error_code ec;
    if (dir.empty() || !fs::exists(path, ec)) {
        LOGR("subtitles: no resources\\subtitles.toml, only the game's own subtitles");
        return;
    }
    try {
        toml::table t = toml::parse_file(path.string());
        if (const toml::table* lines = t["lines"].as_table()) {
            for (const auto& [key, node] : *lines) {
                const std::string k(key.str());
                const std::optional<std::string> text = node.value<std::string>();
                char* end = nullptr;
                uint32_t id = uint32_t(std::strtoul(k.c_str(), &end, 16));
                if (!text || text->empty() || k.size() != 8 || *end) continue;
                std::string s = ToLatin1(*text);
                if (s.size() > kMaxText) s.resize(kMaxText);
                g_lines[id] = std::move(s);
            }
        }
        LOGR("subtitles: %zu lines from %s", g_lines.size(), path.string().c_str());
    } catch (const toml::parse_error& e) {
        LOGR("subtitles: %s: %s (line %u); only the game's own subtitles", path.filename().string().c_str(),
             std::string(e.description()).c_str(), unsigned(e.source().begin.line));
    }
}

std::string GuestString(uint32_t va, uint32_t limit) {
    const char* s = reinterpret_cast<const char*>(::kernel::g_base + va);
    return std::string(s, strnlen(s, limit));
}

// The sample header goes on after its user data item: items of a tag byte, a length byte (0xFF: a big-endian
// dword follows) and a big-endian value; 0xFC padding, 0xFD/0xFE without a length, 0xFF the end (0xC6480). The
// sample's rate is tag 0x84 (24000 when absent, as 0xC3840 starts it), its length in samples tag 0x85.
float SampleSeconds(uint32_t p) {
    uint32_t rate = 24000, samples = 0;
    for (int n = 0; n < 64; n++) {
        uint8_t tag = ::kernel::g_base[p];
        if (tag == 0xFC || tag == 0xFD) { p++; continue; }
        if (tag == 0xFE || tag == 0xFF) break;
        uint32_t len = ::kernel::g_base[p + 1];
        p += 2;
        if (len == 0xFF) {
            len = 0;
            for (int i = 0; i < 4; i++) len = (len << 8) | ::kernel::g_base[p + i];
            p += 4;
        }
        if (len > 0x10000) break;
        uint32_t value = 0;
        for (uint32_t i = 0; i < len && i < 4; i++) value = (value << 8) | ::kernel::g_base[p + i];
        if (tag == 0x84) rate = value;
        if (tag == 0x85) samples = value;
        p += len;
    }
    if (rate < 4000 || rate > 96000 || !samples) return 0;
    float s = float(samples) / float(rate);
    return s > 0.2f && s < 120.f ? s : 0;
}

void Show(X86Context& ctx, const std::string& text, float seconds, uint32_t colour) {
    if (!g_text) g_text = mem::AllocSystem(uint32_t(kMaxText + 16), 16);
    if (!g_text) return;
    std::memcpy(::kernel::g_base + g_text, text.c_str(), text.size() + 1);
    uint32_t bits;
    std::memcpy(&bits, &seconds, 4);
    ::kernel::CallGuest(ctx, kDisplaySubtitle, {g_text, bits, colour});
}

// a LUMS chunk's key: FNV-1a over its Spanish string, a zero byte and its Italian string (as resources\subtitles.toml)
uint32_t KeyOf(uint32_t chunk, std::string* italian = nullptr) {
    auto slot = [&](uint32_t i) { return chunk + 0x28 + R32(chunk + 0x14 + 4 * i); };
    std::string es = GuestString(slot(kSpanish), 1024), it = GuestString(slot(kItalian), 1024);
    if (italian) *italian = it;
    return Fnv1a(it, Fnv1a(es + '\0'));
}

// Voice lines the game plays at a level's start that don't belong there (refused for the first seconds of a level). At
// the start of Rough Landing (2_1), as the player lands, the level script plays a random "Let's go" line for a soldier
// (its sound group call, 0x21960) and sends AEMS event 15, which plays "Get down! Get down!"; both cut into the opening
// dialogue. All of these are in 2_1's banks only.
constexpr uint32_t kMutedAtStart[] = {
    0xFF9AD621,  // "Get down! Get down!" (21Load banks)
    0xD7C710E4,  // "Let's go!" (21Load banks)
    0x36CD8079,  // "Come on, Jimmy." (21ScrBnk)
    0x38A71C0C,  // "Let's go." (21ScrBnk)
};
constexpr int64_t kStartMs = 3000;  // after the level's first gameplay frame

std::atomic<int> g_start_state{0};     // 0 none, 1 level loading (from the decal reset), 2 playing
std::atomic<int64_t> g_start_until{0}; // steady clock ms

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

// the subtitle key of a sample header's LUMS block (0 none): items from header + 4 (0xC44E0), user data tag 0x14
uint32_t HeaderKey(uint32_t header) {
    uint32_t p = header + 4;
    for (int n = 0; n < 64; n++) {
        uint8_t tag = ::kernel::g_base[p];
        if (tag == 0xFC || tag == 0xFD) { p++; continue; }
        if (tag == 0xFE || tag == 0xFF) return 0;
        uint32_t len = ::kernel::g_base[p + 1];
        p += 2;
        if (len == 0xFF) {
            len = 0;
            for (int i = 0; i < 4; i++) len = (len << 8) | ::kernel::g_base[p + i];
            p += 4;
        }
        if (len > 0x10000) return 0;
        if (tag == 0x14) {
            for (uint32_t chunk = p; chunk + 8 <= p + len;) {
                uint32_t t = R32(chunk), l = R32(chunk + 4);
                if (t == kLums) return R32(chunk + 8) > kItalian && R32(chunk + 8) <= 8 ? KeyOf(chunk) : 0;
                if ((t != kLsyn && t != kTbus) || l < 8) break;
                chunk += l;
            }
        }
        p += len;
    }
    return 0;
}


}  // namespace


void Delivered(X86Context& ctx, uint32_t args) {
    uint32_t type = R32(args), data = R32(args + 4), size = R32(args + 8);
    if (type != 1 || !data || size < 8) return;  // the game shows type 1 only: a sample starting
    if (R32(data) == kSpil) return;
    for (uint32_t chunk = data; chunk + 8 <= data + size;) {
        uint32_t tag = R32(chunk), len = R32(chunk + 4);
        if (tag == kLums) {
            uint32_t count = R32(chunk + 8), language = R32(kShell + kLanguage);
            if (count <= kItalian || count > 8) return;
            auto slot = [&](uint32_t i) { return chunk + 0x28 + R32(chunk + 0x14 + 4 * i); };
            if (language < count && ::kernel::g_base[slot(language)]) return;  // the game showed it
            if (!g_loaded) Load();
            std::string it;
            uint32_t key = KeyOf(chunk, &it);
            auto found = g_lines.find(key);
            bool on = (R32(kOptions) & 1) != 0;
            float seconds = SampleSeconds(data + size);
            DEV_LOG("subtitles: %08x %.2f s, %s: %.60s", key, seconds,
                    found == g_lines.end() ? "not in the table" : on ? "shown" : "Subtitles off", it.c_str());
            if (found == g_lines.end() || !on) return;
            uint32_t colour = R32(kColours + 4 * std::min<uint32_t>(R32(chunk + 0x10), 3));
            Show(ctx, found->second, seconds > 0 ? seconds : 5.f, colour);
            return;
        }
        if ((tag != kLsyn && tag != kTbus) || len < 8) return;  // the game stops there too
        chunk += len;
    }
}

void Present() {
    uint8_t& options = ::kernel::g_base[kOptions];
    bool ours = std::atomic_ref<bool>(g_enabled).load();
    if (bool(options & 1) != ours) options = uint8_t((options & ~1u) | (ours ? 1u : 0u));
}

void ShellMessage(uint32_t before) {
    bool after = (::kernel::g_base[kOptions] & 1) != 0;
    if (after == bool(before & 1)) return;
    std::atomic_ref<bool>(g_enabled).store(after);  // the game's Subtitles screen changed it
    pcmenu::SaveSoon();
}

// The popup handler ([0x17C298]): 5 kinds of popup, 4 slots each (count [0x147FA4]), 0x4C bytes a slot from +0;
// subtitles are kind 1 (+0x130). Slot: +2 x, +4 y (int16 pixels), +0x18 empty, +0x19 the text. The subtitle font is
// handler +0x5F8. The draw (0x842F0) prints a subtitle at (+2, +4) and draws the band from y [0x138168] to
// [0x138164] (in 448ths of the screen, times [0x2FC0F8]); nothing else reads those two.
void PopupsDrawing(X86Context& ctx, uint32_t handler) {
    constexpr uint32_t kSlots = 0x147FA4, kScaleX = 0x2FC0F4, kScaleY = 0x2FC0F8;
    constexpr uint32_t kBandTop = 0x138168, kBandBottom = 0x138164, kMeasure = 0x9A820;
    uint8_t* b = ::kernel::g_base;
    auto f32 = [b](uint32_t a) { float f; std::memcpy(&f, b + a, 4); return f; };
    if (!handler) return;
    uint32_t font = R32(handler + 0x5F8);
    float sx = f32(kScaleX), sy = f32(kScaleY);
    if (!font || !(sx > 0) || !(sy > 0)) return;
    uint32_t data = R32(font + 0x24);
    float top = 1e9f, bottom = -1e9f;
    uint32_t count = std::min<uint32_t>(R32(kSlots), 4);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t slot = handler + 0x130 + i * 0x4C;
        if (b[slot + 0x18] || !b[slot + 0x19] || !data) continue;
        uint32_t saved = ctx.esp;
        ctx.esp = (ctx.esp - 0x40) & ~0xFu;
        uint32_t out = ctx.esp;
        std::memset(b + out, 0, 16);
        ctx.esp -= 0x10;
        ::kernel::CallGuest(ctx, kMeasure, {data, slot + 0x19, out, out + 4, out + 8, out + 12});
        ctx.esp = saved;
        float my = f32(out + 4), w = f32(out + 8), h = f32(out + 12);
        if (!(w > 0 && w < 4000)) continue;
        if (!(h > 0 && h < 400)) h = 20 * sy;
        if (!(my > -400 && my < 400)) my = 0;
        int16_t x = int16_t(std::lround(320.0f * sx - w / 2)), y;
        std::memcpy(b + slot + 2, &x, 2);
        std::memcpy(&y, b + slot + 4, 2);
        top = std::min(top, y + my);
        bottom = std::max(bottom, y + my + h);
    }
    // the band: the game's (322 to 448) until a line is measured, then the lines with a margin
    float band_top = 322.0f, band_bottom = 448.0f;
    if (bottom > top) {
        float pad = 6.0f * sy;
        band_top = std::max(0.0f, (top - pad) / sy);
        band_bottom = std::min(448.0f, (bottom + pad) / sy);
    }
    std::memcpy(b + kBandTop, &band_top, 4);
    std::memcpy(b + kBandBottom, &band_bottom, 4);
}

void LevelStarting() {
    g_start_state = 1;
}

void GameFrame() {
    if (g_start_state == 1) {
        g_start_until = NowMs() + kStartMs;
        g_start_state = 2;
    }
}

bool MutedSample(uint32_t handle, uint32_t index) {
    int state = g_start_state.load();
    if (state == 0) return false;
    if (state == 2 && NowMs() >= g_start_until.load()) {
        g_start_state = 0;
        return false;
    }
    // the bank and sample header as 0xC3E70 and 0xC3E40 find them: banks at [0x3F0160] (8 bytes each, count
    // [0x3EFF10], +4 nonzero while loading), sample offsets from bank + 0x14 (count at bank + 6)
    if (handle >= ::kernel::R16(0x3EFF10)) return false;
    uint32_t slot = R32(0x3F0160) + handle * 8, bank = R32(slot);
    if (!bank || ::kernel::g_base[slot + 4] || index >= ::kernel::R16(bank + 6)) return false;
    uint32_t offset = R32(bank + 0x14 + index * 4);
    if (!offset) return false;
    uint32_t header = bank + 0x14 + index * 4 + offset;
    uint32_t key = HeaderKey(header);
    for (uint32_t m : kMutedAtStart) {
        if (key != m) continue;
        LOGR("subtitles: %08x not played at the level's start", key);
        return true;
    }
    return false;
}

}  // namespace subtitles
