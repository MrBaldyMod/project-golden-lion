// Hooks for default.xbe. A strong definition replaces the recompiled function at that address; __imp__sub_XXXXXXXX is
// the original.
#include "common/pc_menu.h"
#include "xdk/hle.h"

// the screen's title-safe rectangle (ecx = the screen object): the game keeps a 2.5% border for TVs, which shrinks
// the front end's pictures and the HUD; the tv_safe_area setting decides (src/common/pc_menu.cpp)
X86_EXTERN_FUNC(__imp__sub_0009AA50);
X86_FUNC(sub_0009AA50) {
    uint32_t screen = ctx.ecx;
    __imp__sub_0009AA50(ctx, base);
    pcmenu::SafeAreaComputed(screen);
}
