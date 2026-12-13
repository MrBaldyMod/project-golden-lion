// Gunshots cut off (gunfire.h, docs/sound.md).
//
// EA's AEMS runs each sound event as an instance of a module (a graph from the sound bank). A trigger reaches every
// live instance of the modules that listen to it, and an instance is destroyed (0xBBEB0, cdecl: module, id) when its
// graph says so, stopping its sounds. FireBullet sends event 9 before each shot's event 1; the gunfire modules end
// gunshots still sounding on it. Here the player's last kKept shots are kept while a bank sound of theirs plays: their
// destroy is refused, and done once the sound ends (or after kKeptMs). A full module holding one ends the oldest first,
// so a new sound still plays.
#include "gunfire.h"
#include "lighting.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <vector>

#include "core/log.h"
#include "cpu/x86_context.h"
#include "kernel/kernel.h"

namespace gunfire {

bool g_tails = true;

namespace {

using ::kernel::R16;
using ::kernel::R32;

// EA's voices (docs/sound.md, "The library's voices")
constexpr uint32_t kVoiceCount = 0x3F00F8;  // int16
constexpr uint32_t kVoiceTable = 0x3F015C;
constexpr uint32_t kSoundTime = 0x3F00FC;   // the library's 100 Hz clock, a voice's start time is taken from it
constexpr uint32_t kVoiceSize = 0x88;
constexpr uint32_t kPriority = 0x2A;        // uint8
constexpr uint32_t kStart = 0x2C;
constexpr uint32_t kState = 0x65;           // uint8: 0 free, 1 playing, 2 ending

// AEMS (decomp saems.c; Xbox offsets from 0xBBEB0): module +2 slots, +4 components, +0x10 instance list (+0 array,
// +4 live); instance +0 id, +8 first component; component +0 definition (kind at +4); a player (kind 4) +0x10 out,
// +0x1C voice handle, +0x2C sound (bank sounds 0x4000-0x7FFF)
constexpr uint32_t kCompInfo = 0x15D970;    // 8 bytes a kind, the component size at +5
constexpr uint32_t kKindPlayer = 4;
constexpr uint32_t kDestroy = 0xBBEB0;
constexpr uint32_t kBankRemoval = 0xBC7A5;  // the destroy's call when a bank is removed: never refused

constexpr uint32_t kNone = 0xFFFFFFFF;
constexpr uint32_t kKept = 8;
constexpr int64_t kKeptMs = 5000;

bool g_player_shot = false;  // the shot FireBullet is sending the sound of is the player's
uint32_t g_kept[kKept] = {kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone};  // instance ids, a ring
uint32_t g_kept_next = 0;

struct Waiting {
    uint32_t module, id;
    int64_t since;
};
std::vector<Waiting> g_waiting;  // kept past their module's end

#if MOHF_DEV
// dev build: sounds not played as their module was full, a line a second at most
int64_t g_full_second = 0;
int g_full = 0;
#endif

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

bool Kept(uint32_t id) { return std::find(std::begin(g_kept), std::end(g_kept), id) != std::end(g_kept); }

void Forget(uint32_t id) {
    std::replace(std::begin(g_kept), std::end(g_kept), id, kNone);
    std::erase_if(g_waiting, [id](const Waiting& w) { return w.id == id; });
}

// the module's instance with this id, 0 if none
uint32_t Instance(uint32_t module, uint32_t id) {
    uint32_t list = R32(module + 0x10);
    if (!list) return 0;
    uint32_t slots = uint32_t(std::max<int16_t>(int16_t(R16(module + 2)), 0));
    uint32_t instances = R32(list);
    for (uint32_t i = 0; i < slots; i++) {
        uint32_t at = R32(instances + i * 4);
        if (at && R32(at) == id) return at;
    }
    return 0;
}

// whether the module's instance id has a bank sound still playing on a voice
bool Sounding(uint8_t* base, uint32_t module, uint32_t id) {
    uint32_t instance = Instance(module, id);
    if (!instance) return false;
    uint32_t components = uint32_t(std::max<int16_t>(int16_t(R16(module + 4)), 0));
    uint32_t comp = R32(instance + 8);
    int16_t voices = int16_t(R16(kVoiceCount));
    for (uint32_t c = 0; c < components; c++) {
        uint8_t kind = base[R32(comp) + 4];
        if (kind == kKindPlayer && R32(comp + 0x10)) {
            uint16_t sound = R16(comp + 0x2C);
            uint32_t handle = R32(comp + 0x1C);
            uint32_t voice = handle & 0xFF;
            if (sound >= 0x4000 && sound < 0x8000 && int32_t(handle) >= 0 && int32_t(voice) < voices) {
                uint32_t rec = R32(kVoiceTable) + voice * kVoiceSize;
                if (R32(rec) == handle && base[rec + kState]) return true;
            }
        }
        uint8_t size = base[kCompInfo + kind * 8 + 5];
        if (!size) break;
        comp += size;
    }
    return false;
}

}  // namespace

void Reset() {
    std::fill(std::begin(g_kept), std::end(g_kept), kNone);
    g_waiting.clear();
}

}  // namespace gunfire

using namespace gunfire;

// CWeapon::FireBullet, at 0x9906F: eax = the owner's AsPlayerObject (vtable +0x98), 0 for other soldiers
void MohfShotOwner(X86Context& ctx, uint8_t*) { g_player_shot = ctx.eax != 0; }

// FireBullet, at 0x991D6: eax = the AEMS instance of the shot's sound (event 1, 0x7F780), -1 if none
void MohfShotStarted(X86Context& ctx, uint8_t*) {
    lighting::Shot(ctx.esi);  // every soldier's shot (esi = the weapon): its muzzle flash light (dynamic_lights)
    if (!g_tails || !g_player_shot || int32_t(ctx.eax) < 0) return;
    g_kept[g_kept_next] = ctx.eax;
    g_kept_next = (g_kept_next + 1) % kKept;
}

// the AEMS instance destroy (0xBBEB0; cdecl: module, instance id), at its entry: one of the player's last shots still
// sounding is kept (true: return at once), except when its bank goes
bool MohfAemsDestroy(X86Context& ctx, uint8_t* base) {
    uint32_t module = R32(ctx.esp + 4), id = R32(ctx.esp + 8);
    if (R32(ctx.esp) == kBankRemoval || !Kept(id)) return false;
    if (!Sounding(base, module, id)) {
        Forget(id);
        return false;
    }
    ctx.eax = 0;
    for (const Waiting& w : g_waiting)
        if (w.id == id) return true;
    g_waiting.push_back({module, id, NowMs()});
    return true;
}

// SNDAEMSI_createinstance (0xBC970; cdecl: bank, module, id), at its entry: a full module holding one of the player's
// kept gunshots ends the oldest of them first, so the new sound plays (as event 9 would have made room)
void MohfAemsCreate(X86Context& ctx, uint8_t*) {
    if (std::all_of(std::begin(g_kept), std::end(g_kept), [](uint32_t k) { return k == kNone; })) return;
    uint32_t module = R32(ctx.esp + 8);
    uint32_t list = R32(module + 0x10);
    if (!list || int16_t(R16(list + 4)) < int16_t(R16(module + 2))) return;
    for (uint32_t n = 0; n < kKept; n++) {
        uint32_t id = g_kept[(g_kept_next + n) % kKept];  // oldest first
        if (id == kNone || !Instance(module, id)) continue;
        Forget(id);
        ::kernel::CallGuest(ctx, kDestroy, {module, id});
        return;
    }
}

// the AEMS module update (0xBCEB0, cdecl: timer), at its entry: a kept gunshot whose sounds ended, or kept for
// kKeptMs, is destroyed now, in case its module asked only once
void MohfAemsUpdate(X86Context& ctx, uint8_t* base) {
    if (g_waiting.empty()) return;
    int64_t now = NowMs();
    for (size_t i = 0; i < g_waiting.size();) {
        Waiting w = g_waiting[i];
        if (Sounding(base, w.module, w.id) && now - w.since < kKeptMs) {
            i++;
            continue;
        }
        Forget(w.id);
        ::kernel::CallGuest(ctx, kDestroy, {w.module, w.id});  // gone already: the call finds nothing (-13)
    }
}

// SNDAEMSI_createinstance, at 0xBC98D: the module's instances are all in use, the new sound does not play (the game's
// own limit). The dev build counts them, a line a second at most
void MohfAemsFull(X86Context& ctx, uint8_t*) {
#if MOHF_DEV
    using namespace std::chrono;
    int64_t now = duration_cast<seconds>(steady_clock::now().time_since_epoch()).count();
    if (now != g_full_second) {
        if (g_full) LOGR("sound: %d sounds not played in the last second, their AEMS modules full", g_full);
        g_full_second = now;
        g_full = 0;
    }
    g_full++;
#endif
    (void)ctx;
}

// EA's SNDstop (0xBEE70, cdecl: the voice handle), at its entry. XBE_SOUND_LOG=1 (with the SDK's lines of buffers cut
// short): who stops a sound still playing, the voice's priority and age
void MohfSoundStop(X86Context& ctx, uint8_t* base) {
    static const bool on = [] {
        const char* v = std::getenv("XBE_SOUND_LOG");
        return v && *v && *v != '0';
    }();
    if (!on) return;
    uint32_t handle = R32(ctx.esp + 4);
    uint32_t voice = handle & 0xFF;
    if (int32_t(handle) < 0 || int32_t(voice) >= int16_t(R16(kVoiceCount))) return;
    uint32_t rec = R32(kVoiceTable) + voice * kVoiceSize;
    if (R32(rec) != handle || !base[rec + kState]) return;
    LOGR("sound: stop from %08X: voice %u, priority %u, state %u, age %u", R32(ctx.esp), voice, base[rec + kPriority],
         base[rec + kState], R32(kSoundTime) - R32(rec + kStart));
}
