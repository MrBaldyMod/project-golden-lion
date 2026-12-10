// The game in assets: its files, or a disc image (.iso) with this executable's xbe on it. The xbe must be the one
// this executable was recompiled from; another release's would run its own data under this code. --game=<path> names
// the disc image or folder instead.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <string_view>

#include "app/app.h"
#include "core/log.h"
#include "image_symbols.h"
#include "kernel/crypto.h"
#include "kernel/disc.h"

extern const char kImageSha1[];  // the xbe recompiled into this executable, written by CMake

namespace app {

namespace {

namespace fs = std::filesystem;

// assets beside the exe or in any folder above it (the build output)
fs::path FindAssets() {
    auto dir = ExeDir();
    std::error_code ec;
    for (int i = 0; i < 6; i++) {
        if (fs::is_directory(dir / "assets", ec)) return dir / "assets";
        if (!dir.has_parent_path() || dir.parent_path() == dir) break;
        dir = dir.parent_path();
    }
    return {};
}

// --game=<path> or --game <path>: the game's disc image (.iso) or its folder, in place of assets (from a launcher)
fs::path GameArgument() {
    for (int i = 1; __wargv && i < __argc; i++) {  // the CRT's split command line (wWinMain)
        std::wstring_view arg = __wargv[i];
        if (arg.starts_with(L"--game=")) return fs::path(arg.substr(7));
        if (arg == L"--game" && i + 1 < __argc) return fs::path(__wargv[i + 1]);
    }
    return {};
}

std::wstring Wide(std::string_view text) { return std::wstring(text.begin(), text.end()); }  // ASCII only

std::string Utf8(const std::wstring& text) {
    int length = WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0, nullptr, nullptr);
    std::string out(size_t(length), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), int(text.size()), out.data(), length, nullptr, nullptr);
    return out;
}

// what is wrong with the game, for the player: a message box, or under --prepare a line on stdout, as wrong-input
// for the copy --game named so a launcher asks for it again
void Tell(const std::wstring& text, bool picked) {
    if (Preparing()) PrepareLine((picked ? "wrong-input game " : "") + Utf8(text));
    else MessageBoxW(nullptr, text.c_str(), kGame.short_title, MB_ICONERROR);
}

// the xbe this executable was recompiled from, or another release of it with its own config
bool Runs(const std::string& sha) {
    if (sha == kImageSha1) return true;
    for (auto& [xbe, release] : kGame.releases)
        if (std::string_view(xbe) == IMAGE_XBE && sha == release) return true;
    return false;
}

bool ReadHostFile(const fs::path& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return true;
}

}  // namespace

std::string Sha1(const std::vector<uint8_t>& data) {
    alignas(8) uint8_t ctx[128];
    uint8_t digest[20];
    crypto::ShaInit(ctx);
    crypto::ShaUpdate(ctx, data.data(), data.size());
    crypto::ShaFinal(ctx, digest);
    std::string hex;
    for (uint8_t b : digest) {
        hex += "0123456789abcdef"[b >> 4];
        hex += "0123456789abcdef"[b & 15];
    }
    return hex;
}

bool FindGame(GameFiles& game) {
    fs::path picked = GameArgument(), assets;
    std::vector<fs::path> isos;
    std::error_code ec;
    if (!picked.empty()) {
        // a folder is read as assets is; a disc image alone, with its folder as the game's folder as in assets
        if (fs::is_directory(picked, ec)) {
            assets = picked;
        } else if (fs::is_regular_file(picked, ec)) {
            assets = picked.parent_path();
            isos.push_back(picked);
        }
    } else if (assets = FindAssets(); !assets.empty()) {
        for (auto& e : fs::directory_iterator(assets, ec)) {
            std::wstring ext = e.path().extension().wstring();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
            if (ext == L".iso" && e.is_regular_file(ec)) isos.push_back(e.path());
        }
    }
    std::sort(isos.begin(), isos.end());
    bool picked_image = !picked.empty() && !isos.empty();  // no extracted files looked for beside it

    // the first copy with this xbe wins, the extracted files before any image; another release is kept to offer
    GameFiles other;
    std::unique_ptr<kernel::Disc> other_disc;
    fs::path other_name;
    auto consider = [&](const fs::path& name, std::vector<uint8_t> xbe, std::unique_ptr<kernel::Disc> disc) {
        std::string sha = Sha1(xbe);
        bool match = Runs(sha);
        LOGR("Game: %s in %s, sha1 %s%s", IMAGE_XBE, name.string().c_str(), sha.c_str(), match ? "" : ", another release");
        if (match) {
            game = {assets, std::move(xbe)};
            kernel::MountDisc(std::move(disc));
            return true;
        }
        if (other_name.empty()) {
            other = {assets, std::move(xbe)};
            other_disc = std::move(disc);
            other_name = name;
        }
        return false;
    };

    std::vector<uint8_t> xbe;
    if (!assets.empty() && !picked_image && ReadHostFile(assets / IMAGE_XBE, xbe) &&
        consider(assets, std::move(xbe), nullptr))
        return true;
    for (const fs::path& iso : isos) {
        auto disc = std::make_unique<kernel::Disc>();
        std::string error;
        if (!disc->Open(iso, error)) {
            LOGW("game: %s: %s", iso.string().c_str(), error.c_str());
            continue;
        }
        if (!disc->Load(IMAGE_XBE, xbe)) {
            LOGW("game: %s has no %s", iso.string().c_str(), IMAGE_XBE);
            continue;
        }
        if (consider(iso, std::move(xbe), std::move(disc))) return true;
    }

    if (other_name.empty()) {
        if (picked.empty()) Tell(kGame.missing, false);
        else
            Tell(L"No " + Wide(IMAGE_XBE) + L" found in " + picked.wstring() +
                     L". Pick the game's disc image (.iso), or its folder with " + Wide(IMAGE_XBE) + L" in it.",
                 true);
        return false;
    }
    if (Preparing()) {  // nobody to ask: another release is refused
        Tell(other_name.filename().wstring() +
                 L" is a different release of the game than this build was made from, and will most likely crash.",
             !picked.empty());
        return false;
    }
    std::wstring text = other_name.filename().wstring() +
                        L" is a different release of the game than this build was made from, and will most likely "
                        L"crash.\n\nStart it anyway?";
    if (MessageBoxW(nullptr, text.c_str(), kGame.short_title, MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) return false;
    game = std::move(other);
    kernel::MountDisc(std::move(other_disc));
    return true;
}

}  // namespace app
