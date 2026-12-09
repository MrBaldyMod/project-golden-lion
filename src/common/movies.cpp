// Skipping the boot movies (movies.h).
#include "movies.h"

#include <cstring>

#include "core/log.h"

namespace movies {

bool g_skip_intros = false;

void Opening(uint8_t* base, uint32_t path) {
    if (!g_skip_intros || !path) return;
    char* s = reinterpret_cast<char*>(base + path);
    constexpr char kDir[] = "data\\Movies\\";
    if (_strnicmp(s, kDir, sizeof(kDir) - 1) != 0) return;
    const char* name = s + sizeof(kDir) - 1;
    for (const char* boot : {"ealogo", "title", "intro"}) {
        if (_strnicmp(name, boot, std::strlen(boot)) != 0) continue;
        LOGR("movies: skip_intros, %s not played", s);
        std::strcpy(s + sizeof(kDir) - 1, "none.mpc");  // shorter than any boot movie's name: fits its buffer
        return;
    }
}

}  // namespace movies
