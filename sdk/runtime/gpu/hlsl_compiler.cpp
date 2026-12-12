// which d3dcompiler_47.dll the HLSL compiles use, see hlsl_compiler.h
#include "gpu/hlsl_compiler.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <delayimp.h>

#include <cstring>
#include <string>

#include "app/app.h"
#include "core/log.h"

namespace gpu {

namespace {

constexpr wchar_t kName[] = L"d3dcompiler_47.dll";

bool UnderWine() { return GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr; }

// Wine's own DLLs carry this text in their DOS stub
bool WineBuiltin(HMODULE m) {
    static const char kTag[] = "Wine builtin DLL";
    return std::memcmp(reinterpret_cast<const char*>(m) + 0x40, kTag, sizeof kTag - 1) == 0;
}

HMODULE Load() {
    std::wstring beside = (app::ExeDir() / kName).wstring();
    HMODULE m = nullptr;
    // under Wine the copy shipped beside the executable (Microsoft's), when the DLL overrides let Wine take it
    if (UnderWine()) m = LoadLibraryW(beside.c_str());
    // Windows: its own, the one the executable always used; a copy beside the executable only when it has none
    if (!m) m = LoadLibraryExW(kName, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!m) m = LoadLibraryW(beside.c_str());
    if (!m) {
        LOGE("hlsl compiler: %ls could not be loaded", kName);
        return nullptr;
    }
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(m, path, MAX_PATH);
    LOGR("hlsl compiler: %ls%s", path, UnderWine() && WineBuiltin(m) ? " (Wine's own)" : "");
    return m;
}

// the delay-load helper asks here before it loads d3dcompiler_47.dll by name: our code's and imgui's imports
FARPROC WINAPI DelayHook(unsigned note, PDelayLoadInfo info) {
    if (note == dliNotePreLoadLibrary && info && info->szDll && _stricmp(info->szDll, "d3dcompiler_47.dll") == 0)
        return reinterpret_cast<FARPROC>(HlslCompilerModule());
    return nullptr;
}

}  // namespace

HMODULE HlslCompilerModule() {
    static const HMODULE m = Load();
    return m;
}

}  // namespace gpu

extern "C" const PfnDliHook __pfnDliNotifyHook2 = gpu::DelayHook;
