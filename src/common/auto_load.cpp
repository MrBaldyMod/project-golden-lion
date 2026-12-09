// Loading the last game at launch (auto_load.h, docs/auto_load.md).
#include "auto_load.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#include "app/app.h"
#include "core/log.h"
#include "kernel/kernel.h"

namespace autoload {

bool g_enabled = true;

namespace {

namespace fs = std::filesystem;

constexpr uint32_t kProgress = 0x2FA430;       // the progress object
constexpr uint32_t kCarried = 0x18F0;          // byte: progress carried over from the loader data (0x7D000)
constexpr uint32_t kSaves = 0x1910;            // the save manager
constexpr uint32_t kSavesList = 0x4C;          // its list of found saves, 0x208 bytes each
constexpr uint32_t kEntrySize = 0x208;         // +0 the save's folder (char[0x104], ends in '\'), +0x104 its name
constexpr uint32_t kMaxEntries = 0xF3C0 / kEntrySize;
constexpr uint32_t kHardDisk = 0;              // device 0 is the hard disk (0x787E0), 1-8 the memory units
constexpr uint32_t kSelectDevice = 0x78220;    // save manager (device): bool
constexpr uint32_t kListSaves = 0x783D0;       // save manager (): the number of saves found on the device
constexpr uint32_t kLoadGame = 0x7DEE0;        // progress (device, index): bool, the mission log's Load
constexpr uint32_t kAfterLoad = 0x7D250;       // progress (): the script calls it after a load that worked; it
                                               // applies the game's sound options through the object below
constexpr uint32_t kSoundObject = 0x1B9630;    // pointer, null until the sound is set up (after the front end's setup)

bool g_tried = false;
bool g_apply_pending = false;  // kAfterLoad still to run once the sound object exists

fs::path RecordPath() {
    int n = app::Instance();
    return app::ExeDir() / (n > 1 ? L"hdd" + std::to_wstring(n) : std::wstring(L"hdd")) / L"last_save.txt";
}

uint32_t Entry(uint32_t index) { return ::kernel::R32(::kernel::R32(kProgress + kSaves) + kSavesList) + index * kEntrySize; }

// the save's folder name (the last part of its guest path), e.g. 004C0F7A0F54
std::string Folder(const std::string& dir) {
    std::string s = dir;
    while (!s.empty() && (s.back() == '\\' || s.back() == '/')) s.pop_back();
    size_t at = s.find_last_of("\\/:");
    return at == std::string::npos ? s : s.substr(at + 1);
}

std::string ReadRecord() {
    std::ifstream f(RecordPath());
    std::string line;
    std::getline(f, line);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    return line;
}

}  // namespace

void Loaded(uint32_t device, uint32_t index, bool ok) {
    if (!ok || index >= kMaxEntries) return;
    std::string folder = Folder(::kernel::ReadCString(Entry(index), 0x104));
    if (folder.empty()) return;
    std::error_code ec;
    fs::create_directories(RecordPath().parent_path(), ec);
    std::ofstream f(RecordPath(), std::ios::trunc);
    f << folder << "\n";
    LOGR("auto load: game %s loaded (device %u, entry %u), remembered", folder.c_str(), device, index);
}

void FrontEndReady(X86Context& ctx) {
    if (g_tried) return;
    g_tried = true;
    if (!g_enabled) return;
    if (::kernel::R32(kProgress + kCarried) & 0xFF) {
        LOGR("auto load: progress carried over, nothing loaded");
        return;
    }
    uint32_t saves = ::kernel::R32(kProgress + kSaves);
    if (!saves) return;

    uint32_t ecx = ctx.ecx, eax = ctx.eax;
    ctx.ecx = saves;
    bool present = (::kernel::CallGuest(ctx, kSelectDevice, {kHardDisk}) & 0xFF) != 0;
    uint32_t count = 0;
    if (present) {
        ctx.ecx = saves;
        count = ::kernel::CallGuest(ctx, kListSaves, {});
    }
    if (count > kMaxEntries) count = 0;
    if (!count) {
        LOGR("auto load: no saved games, starting fresh");
        ctx.ecx = ecx, ctx.eax = eax;
        return;
    }

    // the newest game.xsv, and the remembered one
    std::string remembered = ReadRecord();
    int newest = -1, recorded = -1;
    fs::file_time_type newest_time{};
    for (uint32_t i = 0; i < count; ++i) {
        std::string dir = ::kernel::ReadCString(Entry(i), 0x104);
        std::string folder = Folder(dir);
        if (!remembered.empty() && _stricmp(folder.c_str(), remembered.c_str()) == 0) recorded = int(i);
        std::string host = ::kernel::ResolvePath(dir + "game.xsv", 0);
        std::error_code ec;
        fs::file_time_type t = host.empty() ? fs::file_time_type{} : fs::last_write_time(fs::path(host), ec);
        if (host.empty() || ec) {
            LOGR("auto load: entry %u %s has no game.xsv on the host", i, dir.c_str());
            continue;
        }
        if (newest < 0 || t > newest_time) newest = int(i), newest_time = t;
    }
    int pick = newest;
    const char* why = "last saved";
    if (recorded >= 0) {
        std::error_code ec;
        fs::file_time_type t = fs::last_write_time(RecordPath(), ec);
        if (!ec && (newest < 0 || t >= newest_time)) pick = recorded, why = "last loaded";
    }
    if (pick < 0) {
        LOGR("auto load: %u saved games, none readable, starting fresh", count);
        ctx.ecx = ecx, ctx.eax = eax;
        return;
    }

    std::string folder = Folder(::kernel::ReadCString(Entry(uint32_t(pick)), 0x104));
    ctx.ecx = kProgress;
    bool ok = (::kernel::CallGuest(ctx, kLoadGame, {kHardDisk, uint32_t(pick)}) & 0xFF) != 0;
    g_apply_pending = ok;  // at boot the sound object isn't made yet: kAfterLoad waits for it (Frame)
    LOGR("auto load: %u saved games, %s is %s (entry %d): %s", count, folder.c_str(), why, pick,
         ok ? "loaded" : "load failed, starting fresh");
    ctx.ecx = ecx, ctx.eax = eax;
}

void Frame(X86Context& ctx) {
    if (!g_apply_pending || !::kernel::R32(kSoundObject)) return;
    g_apply_pending = false;
    uint32_t ecx = ctx.ecx, eax = ctx.eax;
    ctx.ecx = kProgress;
    ::kernel::CallGuest(ctx, kAfterLoad, {});
    ctx.ecx = ecx, ctx.eax = eax;
    LOGR("auto load: the loaded game's sound options applied");
}

}  // namespace autoload
