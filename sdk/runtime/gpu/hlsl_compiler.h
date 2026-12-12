#pragma once
// d3dcompiler_47.dll is delay-loaded (XbeRecomp.cmake) and chosen here on first use: Windows' own in System32 as
// always; under Wine the copy shipped beside the executable, Microsoft's, since Wine's own compiler rejects parts of
// the HLSL the renderers write. Wine takes a DLL beside the program over its own only with an override, so a release
// runs it with WINEDLLOVERRIDES=d3dcompiler_47=n,b (RecompLauncher's start env); without one Wine's own is used.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

namespace gpu {

// the compiler module, loaded on the first call; null when none could be
HMODULE HlslCompilerModule();

}  // namespace gpu
