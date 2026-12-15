// The game in assets: its files, or a disc image (.iso) with this executable's xbe on it. The xbe must be the one
// this executable was recompiled from; another release's would run its own data under this code. --game=<path> names
// the disc image or folder instead. With neither, the game the player picked before (game_path in the settings file),
// else an open file dialog asks for it and the settings file keeps the choice.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstdlib>
#include <cwctype>
#include <fstream>
#include <memory>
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

namespace {

// a copy of another release, kept to offer when no copy of this one is found
struct Other {
    GameFiles files;
    std::unique_ptr<kernel::Disc> disc;
    fs::path name;
};

// the game at where: a folder (its xbe, then the disc images in it) or a disc image, whose folder is the game's
// folder as assets is. True when it is this build's release, mounted; another release goes into other (the first)
bool Look(const fs::path& where, GameFiles& game, Other& other) {
    fs::path dir;
    std::vector<fs::path> isos;
    std::error_code ec;
    bool image = false;
    if (fs::is_directory(where, ec)) {
        dir = where;
        for (auto& e : fs::directory_iterator(dir, ec)) {
            std::wstring ext = e.path().extension().wstring();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) { return wchar_t(std::towlower(c)); });
            if (ext == L".iso" && e.is_regular_file(ec)) isos.push_back(e.path());
        }
        std::sort(isos.begin(), isos.end());
    } else if (fs::is_regular_file(where, ec)) {
        dir = where.parent_path();
        isos.push_back(where);
        image = true;  // no extracted files looked for beside it
    } else {
        return false;
    }

    // the first copy with this xbe wins, the extracted files before any image
    auto consider = [&](const fs::path& name, std::vector<uint8_t> xbe, std::unique_ptr<kernel::Disc> disc) {
        std::string sha = Sha1(xbe);
        bool match = Runs(sha);
        LOGR("Game: %s in %s, sha1 %s%s", IMAGE_XBE, name.string().c_str(), sha.c_str(), match ? "" : ", another release");
        if (match) {
            game = {dir, std::move(xbe)};
            kernel::MountDisc(std::move(disc));
            return true;
        }
        if (other.name.empty()) other = {{dir, std::move(xbe)}, std::move(disc), name};
        return false;
    };

    std::vector<uint8_t> xbe;
    if (!image && ReadHostFile(dir / IMAGE_XBE, xbe) && consider(dir, std::move(xbe), nullptr)) return true;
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
    return false;
}

// another release than this build's: started only if the player says so (never under --prepare)
bool OfferOther(GameFiles& game, Other& other, bool picked) {
    std::wstring text = other.name.filename().wstring() +
                        L" is a different release of the game than this build was made from, and will most likely crash.";
    if (Preparing()) {  // nobody to ask: another release is refused
        Tell(text, picked);
        return false;
    }
    text += L"\n\nStart it anyway?";
    if (MessageBoxW(nullptr, text.c_str(), kGame.short_title, MB_ICONWARNING | MB_YESNO | MB_DEFBUTTON2) != IDYES) return false;
    game = std::move(other.files);
    kernel::MountDisc(std::move(other.disc));
    return true;
}

fs::path FromUtf8(const std::string& text) {
    int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
    std::wstring out(size_t(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), out.data(), length);
    return fs::path(out);
}

// the open file dialog: a disc image, or the xbe in the game's folder (the folder is returned); empty when cancelled
fs::path PickGame() {
    HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    fs::path picked;
    IFileOpenDialog* dialog = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        std::wstring xbe = Wide(IMAGE_XBE);
        std::wstring types = L"*.iso;" + xbe;
        std::wstring label = L"Disc image (.iso) or " + xbe;
        COMDLG_FILTERSPEC filter[] = {{label.c_str(), types.c_str()}, {L"All files", L"*.*"}};
        dialog->SetFileTypes(2, filter);
        std::wstring title = std::wstring(L"Find ") + kGame.short_title + L": its disc image (.iso) or " + xbe;
        dialog->SetTitle(title.c_str());
        FILEOPENDIALOGOPTIONS options = 0;
        dialog->GetOptions(&options);
        dialog->SetOptions(options | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM);
        IShellItem* item = nullptr;
        if (SUCCEEDED(dialog->Show(nullptr)) && SUCCEEDED(dialog->GetResult(&item))) {
            PWSTR name = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &name))) {
                picked = name;
                CoTaskMemFree(name);
            }
            item->Release();
        }
        dialog->Release();
    }
    if (SUCCEEDED(com)) CoUninitialize();
    // the xbe stands for its folder, with the rest of the game's files beside it
    if (_wcsicmp(picked.filename().c_str(), Wide(IMAGE_XBE).c_str()) == 0) picked = picked.parent_path();
    return picked;
}

// no game found: the player picks it, and the settings file keeps the choice for the next launches
bool AskForGame(GameFiles& game, const fs::path& lost) {
    std::wstring text =
        lost.empty() ? std::wstring(kGame.short_title) + L" needs your copy of the game.\n\nChoose its disc image (.iso), or " +
                           Wide(IMAGE_XBE) + L" in the game's folder. It is remembered for the next time."
                     : L"The game is no longer at " + lost.wstring() + L".\n\nChoose its disc image (.iso), or " +
                           Wide(IMAGE_XBE) + L" in the game's folder.";
    if (MessageBoxW(nullptr, text.c_str(), kGame.short_title, MB_ICONINFORMATION | MB_OKCANCEL) != IDOK) return false;
    for (;;) {
        fs::path picked = PickGame();
        if (picked.empty()) return false;
        Other other;
        bool found = Look(picked, game, other);
        if (!found && !other.name.empty()) found = OfferOther(game, other, false);
        if (found) {
            Get().game_path = Utf8(picked.wstring());
            Save();
            LOGR("Game: remembered %s", Get().game_path.c_str());
            return true;
        }
        if (!other.name.empty()) continue;  // another release, not started: pick again
        text = L"No " + Wide(IMAGE_XBE) + L" found in " + picked.wstring() + L".\n\nChoose the game's disc image (.iso), or " +
               Wide(IMAGE_XBE) + L" in its folder.";
        if (MessageBoxW(nullptr, text.c_str(), kGame.short_title, MB_ICONWARNING | MB_OKCANCEL) != IDOK) return false;
    }
}

}  // namespace

// --game first (a launcher's pick), then assets, then the game the player picked before; with none of them, the
// player is asked (not under --prepare)
bool FindGame(GameFiles& game) {
    Other other;
    if (fs::path picked = GameArgument(); !picked.empty()) {
        if (Look(picked, game, other)) return true;
        if (!other.name.empty()) return OfferOther(game, other, true);
        Tell(L"No " + Wide(IMAGE_XBE) + L" found in " + picked.wstring() +
                 L". Pick the game's disc image (.iso), or its folder with " + Wide(IMAGE_XBE) + L" in it.",
             true);
        return false;
    }
    if (fs::path assets = FindAssets(); !assets.empty() && Look(assets, game, other)) return true;
    fs::path saved = Get().game_path.empty() ? fs::path() : FromUtf8(Get().game_path);
    if (!saved.empty() && Look(saved, game, other)) return true;
    if (!other.name.empty()) return OfferOther(game, other, false);
    if (Preparing()) {
        Tell(kGame.missing, false);
        return false;
    }
    return AskForGame(game, saved);
}

}  // namespace app
