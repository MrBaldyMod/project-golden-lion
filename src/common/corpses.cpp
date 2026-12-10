// Bodies that stay (corpses.h, docs/corpses.md).
//
// A soldier's death in its script (soldiera_roamer and the special classes alike): DisableCollision, FadeOut(6-8 s),
// a timer, then DestroyObject on itself. That marks the soldier for destruction (0x56200): it leaves the scene at once
// and two frames later its Destroy runs BSGO_Soldier::Destroy (0x316F0), which counts one active soldier fewer, takes
// it off the German list, cleans the soldier up (volumes, weapons, AI), gives it back to the animated object pool and
// destroys its script. Here FadeOut is skipped, the body is drawn from our list from the moment it leaves the scene,
// and the destroy does all of that except the clean-up and the pool: the soldier object stays as the body.
#include "corpses.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <vector>

#include "core/log.h"
#include "core/snapshot.h"
#include "cpu/x86_context.h"
#include "frame_rate.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

// a line for each body kept and freed, in the dev build only
#if MOHF_DEV
#define CORPSE_LOG(...) LOGR(__VA_ARGS__)
#include "dev/dev.h"  // the scene check (src/dev/scene_check.cpp)
#define SCENE_EVENT(...) dev::SceneEvent(__VA_ARGS__)
#define SCENE_CHECK(where) dev::SceneCheck(where)
#else
#define CORPSE_LOG(...) ((void)0)
#define SCENE_EVENT(...) ((void)0)
#define SCENE_CHECK(where) ((void)0)
#endif

namespace corpses {

bool g_enabled = false;
uint32_t g_max = kMaxDefault;

namespace {

using ::kernel::CallGuest;
using ::kernel::R32;
using ::kernel::W32;

// soldier (CSoldierObject)
constexpr uint32_t kCullLocal = 0x22F0;   // culling volume (box), IsVisible (0x55F90) and bounding volume 0
constexpr uint32_t kHitLocal = 0x22F4;    // animated (per-bone hit) volume, bounding volume 1
constexpr uint32_t kCullWorld = 0x22F8;
constexpr uint32_t kHitWorld = 0x22FC;
constexpr uint32_t kScript = 0x2300;      // its script object
constexpr uint32_t kVelocity = 0x2340;    // three floats, zeroed by FadeOut
constexpr uint32_t kDoodad = 0x3750;      // the AI doodad; +4 its controller, deleted by the doodad's CleanUp
constexpr uint32_t kWeapons = 0x4548;     // nine weapons
constexpr uint32_t kAttached = 0x456C;    // eight attachments (by attach point) and their types at +0x20
constexpr uint32_t kAttachTypes = 0x458C;
// the culling volumes are CVolBoxes (0x50 bytes, vtable only, no pointers) from the box pool 0x186118 (450 of them);
// the draw sets the local one's extents from the pose each time (vtable +0x128, 0x58DD0 -> 0x8A030)
constexpr uint32_t kBoxSize = 0x50;
constexpr uint32_t kFading = 0x46A0;      // byte; the fade's time +0x46A4 and length +0x46A8 (seconds), weapons
constexpr uint32_t kFadeTime = 0x46A4;    // removed +0x46B0: the draw (0x68B60) fades the body from half way and
constexpr uint32_t kFadeLength = 0x46A8;  // removes the weapons at three quarters
constexpr uint32_t kWeaponsRemoved = 0x46B0;
constexpr uint32_t kMmgWeapon = 0x477C;   // the mounted gun's weapon every soldier is given
constexpr uint32_t kSoldierVtable = 0x136B98;
// scene node vtable slots
constexpr uint32_t kVDraw = 0x28, kVIsVisible = 0x48, kVIsDrawEnabled = 0x4C;

// BSGO_Soldier (the script's game object)
constexpr uint32_t kBsgoScript = 0x4, kBsgoNext = 0x8, kBsgoPrev = 0xC, kBsgoSoldier = 0xE4;

// globals and functions
constexpr uint32_t kActiveSoldiers = 0x185FC4;
constexpr uint32_t kGermanList = 0x1860EC;
constexpr uint32_t kGameObjects = 0x186150;        // the allocator BSGO_Soldier records come from
constexpr uint32_t kFreeElement = 0x2F3A0;         // thiscall on the allocator; the element
constexpr uint32_t kDestroyBSObject = 0x2EA30;     // cdecl; the script object
constexpr uint32_t kFreeAnimatedVolume = 0x30010;  // cdecl
constexpr uint32_t kFreeBoxVolume = 0x30060;       // cdecl
constexpr uint32_t kCleanUp = 0x68330;             // thiscall on the soldier
constexpr uint32_t kFactory = 0x19A398;            // the animated object pool: +8 free list (link at object +0x2C),
constexpr uint32_t kRelease = 0x57F60;             // +0x10 object size; ReleaseObject, thiscall; the object
constexpr uint32_t kWeaponFactory = 0x19A37C;      // +0xC free list (link at weapon +0x24)
constexpr uint32_t kDestroyWeapon = 0x99B60;       // thiscall on the weapon factory; the weapon
constexpr uint32_t kScene = 0x2FC188;
constexpr uint32_t kInScene = 0x72590;             // thiscall on the scene; the node: bool
constexpr uint32_t kSceneRemove = 0x74440;         // thiscall on the scene; the node (queued while it updates)
constexpr uint32_t kPaused = 0x2FA370 + 0x6C;      // byte: the game is paused

// the skinning caches (0x36050 init, 0x36120 ages, 0x36160 find or take): a slot a drawn animated object, keyed by
// it, with its skinned vertices and bone matrices, two halves by frame parity. A slot is taken from the oldest or an
// empty one; when every slot was used this frame slot 0 is taken again, so an object drawn earlier in the frame is
// shown with another's matrices (the player's arms thrown about). The game has 16 of each; bodies need more
constexpr uint32_t kSkinCaches[] = {0x190284, 0x18FAC8};  // skinned (CAnimated) and hierarchy objects
constexpr uint32_t kSkinAge = 0x36120;   // thiscall: ages the slots once a frame
constexpr uint32_t kSkinSlots = 64;
constexpr uint32_t kSkinReserve = 8;     // left for what is drawn after the bodies (the player's arms and gun)

// a fade for a body that has to go: the draw shows it whole for the first half, then fades it
constexpr float kFadeLengthSeconds = 3.0f;
// pools kept from running dry: below the soft mark the oldest body fades, below the hard one it goes at once
constexpr uint32_t kWeaponsSoft = 16, kWeaponsHard = 4;
constexpr uint32_t kObjectsSoft = 3, kObjectsHard = 1;

struct Corpse {
    uint32_t soldier;
    uint8_t converted;  // its script destroyed: the body is ours
    uint8_t fading;     // on its way out
    uint16_t boxes;     // its culling boxes' slot in g_boxes, kNoBoxes while they are still the pool's
};
constexpr uint16_t kNoBoxes = 0xFFFF;

std::vector<uint32_t> g_dying;  // soldiers whose FadeOut was skipped, not yet out of the scene
std::vector<Corpse> g_corpses;  // oldest first
std::atomic<uint32_t> g_count{0};  // its size, for the dev overlay (UI thread)
uint32_t g_extra = 0, g_extra_count = 0, g_extra_size = 0;  // our pool room (system region)
uint32_t g_boxes = 0, g_box_slots = 0;  // the bodies' culling boxes, two a slot (system region), so the pool keeps its
std::vector<uint8_t> g_box_used;        // own for the living
#if MOHF_DEV
bool g_dev_slimming = false;  // Slim gives guns back itself: the scene check's weapon watch looks away
#endif

bool Enabled() { return std::atomic_ref<bool>(g_enabled).load(std::memory_order_relaxed); }

float RF(uint32_t va) {
    float f;
    std::memcpy(&f, ::kernel::HostPtr(va), 4);
    return f;
}
void WF(uint32_t va, float f) { std::memcpy(::kernel::HostPtr(va), &f, 4); }
uint8_t R8(uint32_t va) { return *static_cast<uint8_t*>(::kernel::HostPtr(va)); }
void W8(uint32_t va, uint8_t v) { *static_cast<uint8_t*>(::kernel::HostPtr(va)) = v; }

Corpse* Find(uint32_t soldier) {
    for (Corpse& c : g_corpses)
        if (c.soldier == soldier) return &c;
    return nullptr;
}

uint32_t ListLength(uint32_t head, uint32_t link) {
    uint32_t n = 0;
    for (uint32_t p = head; p && n < 4096; p = R32(p + link)) n++;
    return n;
}
uint32_t ObjectsFree() { return ListLength(R32(kFactory + 8), 0x2C); }
uint32_t WeaponsFree() { return ListLength(R32(kWeaponFactory + 0xC), 0x24); }

// thiscall helpers: ecx is put back by the caller's own copy, CallGuest restores the rest
uint32_t This(X86Context& ctx, uint32_t self, uint32_t fn, std::initializer_list<uint32_t> args) {
    uint32_t ecx = ctx.ecx;
    ctx.ecx = self;
    uint32_t r = CallGuest(ctx, fn, args);
    ctx.ecx = ecx;
    return r;
}
uint32_t Virtual(X86Context& ctx, uint32_t self, uint32_t slot, std::initializer_list<uint32_t> args) {
    return This(ctx, self, R32(R32(self) + slot), args);
}

// slots of a skinning cache not used this frame
uint32_t SkinFree(uint32_t cache) {
    uint32_t n = R32(cache), keys = R32(cache + 0x10), used = 0;
    for (uint32_t i = 0; i < n; i++) used += R32(keys + 8 * i) && !R32(keys + 8 * i + 4);
    return n - used;
}

bool SkinRoom() {
    for (uint32_t c : kSkinCaches)
        if (SkinFree(c) <= kSkinReserve) return false;
    return true;
}

bool Attached(uint32_t soldier, uint32_t weapon) {
    for (uint32_t k = 0; k < 8; k++)
        if (R32(soldier + kAttached + 4 * k) == weapon && R32(soldier + kAttachTypes + 4 * k)) return true;
    return false;
}

// the culling boxes move to our room (kept in the pool when it is full)
void MoveBoxes(X86Context& ctx, Corpse& c) {
    uint32_t s = c.soldier;
    c.boxes = kNoBoxes;
    if (!g_boxes) return;
    uint32_t slot = 0;
    while (slot < g_box_slots && g_box_used[slot]) slot++;
    if (slot == g_box_slots) return;
    for (uint32_t k = 0; k < 2; k++) {
        uint32_t off = k ? kCullWorld : kCullLocal;
        uint32_t from = R32(s + off), to = g_boxes + (2 * slot + k) * kBoxSize;
        if (!from) return;  // not seen; left as they are
        std::memcpy(::kernel::HostPtr(to), ::kernel::HostPtr(from), kBoxSize);
    }
    for (uint32_t k = 0; k < 2; k++) {
        uint32_t off = k ? kCullWorld : kCullLocal;
        CallGuest(ctx, kFreeBoxVolume, {R32(s + off)});
        W32(s + off, g_boxes + (2 * slot + k) * kBoxSize);
    }
    g_box_used[slot] = 1;
    c.boxes = uint16_t(slot);
}

// the soldier becomes a body: its AI and its hit volumes go now (CleanUp would free them later, so they are cleared),
// its culling boxes move to our room; the guns it holds or dropped stay, the dropped ones out of the scene, the rest go
void Slim(X86Context& ctx, Corpse& c) {
    uint32_t s = c.soldier;
    // the doodad's CleanUp (0x19490, only reached by CleanUp's tail jump, so not a function of its own here): its
    // controller's deleting destructor (vtable slot 0, 1)
    if (uint32_t controller = R32(s + kDoodad + 4)) Virtual(ctx, controller, 0, {1});
    W32(s + kDoodad + 4, 0);
    for (uint32_t off : {kHitLocal, kHitWorld}) {
        if (uint32_t v = R32(s + off)) CallGuest(ctx, kFreeAnimatedVolume, {v});
        W32(s + off, 0);
    }
    MoveBoxes(ctx, c);
    auto keep = [&](uint32_t slot) {
        uint32_t w = R32(slot);
        if (!w || Attached(s, w)) return;
        if (This(ctx, kScene, kInScene, {w}) & 0xFF) {
            SCENE_EVENT("body %08X: dropped weapon %08X out of the scene (scene updating %u)", s, w,
                        R8(kScene + 0x48));
            This(ctx, kScene, kSceneRemove, {w});  // dropped: drawn with the body from now on
            return;
        }
        SCENE_EVENT("body %08X: weapon %08X given back", s, w);
#if MOHF_DEV
        g_dev_slimming = true;
#endif
        This(ctx, kWeaponFactory, kDestroyWeapon, {w});
#if MOHF_DEV
        g_dev_slimming = false;
#endif
        W32(slot, 0);
    };
    for (uint32_t i = 0; i < 9; i++) keep(s + kWeapons + 4 * i);
    keep(s + kMmgWeapon);
}

// the body's room back: its weapons and the rest through the soldier's own CleanUp, then the pool
void Free(X86Context& ctx, const Corpse& c) {
    uint32_t s = c.soldier;
    SCENE_EVENT("body %08X freed", s);
    if (c.boxes != kNoBoxes) {  // ours, not the pool's
        W32(s + kCullLocal, 0);
        W32(s + kCullWorld, 0);
        if (c.boxes < g_box_used.size()) g_box_used[c.boxes] = 0;
    }
    This(ctx, s, kCleanUp, {});
    This(ctx, kFactory, kRelease, {s});
    SCENE_CHECK("a body freed");
}

void StartFade(Corpse& c) {
    c.fading = 1;
    W8(c.soldier + kFading, 1);
    WF(c.soldier + kFadeLength, kFadeLengthSeconds);
    WF(c.soldier + kFadeTime, kFadeLengthSeconds * 0.5f);
    W8(c.soldier + kWeaponsRemoved, 0);
}

// the oldest body not fading yet starts to; false when there is none
bool FadeOldest() {
    for (Corpse& c : g_corpses)
        if (!c.fading) {
            StartFade(c);
            return true;
        }
    return false;
}

// the oldest body whose script is gone is freed at once; false when there is none
bool FreeOldest(X86Context& ctx, const char* why) {
    for (size_t i = 0; i < g_corpses.size(); i++) {
        if (!g_corpses[i].converted) continue;
        Corpse c = g_corpses[i];
        uint32_t s = c.soldier;
        g_corpses.erase(g_corpses.begin() + i);
        Free(ctx, c);
        CORPSE_LOG("corpses: %08X freed at once (%s), %zu left", s, why, g_corpses.size());
        return true;
    }
    return false;
}

}  // namespace

bool FadeOut(uint32_t soldier) {
    if (!Enabled() || R32(soldier) != kSoldierVtable) return false;
    // as FadeOut, without the fade: the body stops where it is
    for (uint32_t k = 0; k < 3; k++) W32(soldier + kVelocity + 4 * k, 0);
    W8(soldier + kWeaponsRemoved, 0);
    if (std::find(g_dying.begin(), g_dying.end(), soldier) == g_dying.end()) g_dying.push_back(soldier);
    return true;
}

bool Dying(uint32_t node) { return std::find(g_dying.begin(), g_dying.end(), node) != g_dying.end(); }

void Marked(uint32_t soldier) {
    g_dying.erase(std::remove(g_dying.begin(), g_dying.end(), soldier), g_dying.end());
    if (!Find(soldier)) g_corpses.push_back({soldier, 0, 0, kNoBoxes});
    CORPSE_LOG("corpses: %08X out of the scene, kept (%zu)", soldier, g_corpses.size());
    SCENE_EVENT("soldier %08X out of the scene, kept", soldier);
}

bool Destroy(X86Context& ctx, uint32_t bsgo) {
    uint32_t s = R32(bsgo + kBsgoSoldier);
    Corpse* c = s ? Find(s) : nullptr;
    if (!c || c->converted) return false;
    // as BSGO_Soldier::Destroy: one active soldier fewer, off the German list
    W32(kActiveSoldiers, R32(kActiveSoldiers) - 1);
    uint32_t next = R32(bsgo + kBsgoNext), prev = R32(bsgo + kBsgoPrev);
    if (prev) W32(prev + kBsgoNext, next);
    if (next) W32(next + kBsgoPrev, prev);
    if (R32(kGermanList) == bsgo) W32(kGermanList, next);
    // the soldier's clean-up and release replaced by the body's
    Slim(ctx, *c);
    // then its script and the record, as the game does
    CallGuest(ctx, kDestroyBSObject, {R32(bsgo + kBsgoScript)});
    W32(s + kScript, 0);
    W32(bsgo + kBsgoScript, 0);
    W32(bsgo + kBsgoSoldier, 0);
    This(ctx, kGameObjects, kFreeElement, {bsgo});
    c->converted = 1;
    CORPSE_LOG("corpses: %08X is a body now; %u weapons, %u soldier slots free", s, WeaponsFree(), ObjectsFree());
    SCENE_EVENT("soldier %08X is a body", s);
    SCENE_CHECK("a body made");
    return true;
}

bool SkinCacheInit(X86Context& ctx) {
    uint32_t cache = ctx.ecx;
    if (std::find(std::begin(kSkinCaches), std::end(kSkinCaches), cache) == std::end(kSkinCaches)) return false;
    uint32_t n = std::max(R32(ctx.esp + 4), kSkinSlots), verts = R32(ctx.esp + 8), bones = R32(ctx.esp + 12);
    uint32_t keys = mem::AllocSystem(n * 8, 0x400);
    uint32_t v0 = mem::AllocSystem(n * verts * 16, 0x400), v1 = mem::AllocSystem(n * verts * 16, 0x400);
    uint32_t b0 = mem::AllocSystem(n * bones * 64, 0x400), b1 = mem::AllocSystem(n * bones * 64, 0x400);
    if (!keys || !v0 || !v1 || !b0 || !b1) {
        for (uint32_t a : {keys, v0, v1, b0, b1})
            if (a) mem::FreeSystem(a);
        LOGR("corpses: no memory for a bigger skinning cache at %08X; the game's own", cache);
        return false;
    }
    W32(cache, n);
    W32(cache + 4, verts);
    W32(cache + 8, bones);
    W32(cache + 0xC, 0);
    W32(cache + 0x10, keys);
    W32(cache + 0x14, v0);
    W32(cache + 0x18, v1);
    W32(cache + 0x1C, b0);
    W32(cache + 0x20, b1);
    LOGR("corpses: skinning cache %08X has %u slots (%u KB)", cache, n,
         (n * 8 + 2 * n * verts * 16 + 2 * n * bones * 64) / 1024);
    ::kernel::Return(ctx, cache, 3);
    return true;
}

// The shadow casters' list (draw context +0x104, the scene's +0x68: data +0, count +8, room +0xC; 20 entries, made by
// the scene's init 0x73B70). A soldier's shadow (+0x46C0) queues itself in it while drawn (0x498A0, its draw slot 1)
// with no bound, and the world's shadows (0x6FC00 -> 0x40D20) draw them. The game never has more than 20 soldiers in
// view; bodies drawn after the living ran past its end into the next heap block (a scene sweep list entry there:
// the crash in the scene's sort, 0x72D90). A body is drawn without its shadow when the list is full
constexpr uint32_t kDcShadows = 0x104;
constexpr uint32_t kShadow = 0x46C0;          // the soldier's shadow; +0x60 its on byte (slot 2, 0x49860, reads it)
constexpr uint32_t kShadowOn = kShadow + 0x60;

bool ShadowRoom(uint32_t dc) {
    uint32_t list = R32(dc + kDcShadows);
    return list && R32(list + 8) < R32(list + 0xC);
}


void Draw(X86Context& ctx, uint32_t dc) {
    if (g_corpses.empty()) return;
    for (uint32_t c : kSkinCaches) This(ctx, c, kSkinAge, {});  // this frame's ages, if nothing was drawn yet
    // newest first: when the caches run short the oldest bodies are the ones not drawn
    uint32_t skipped = 0, shadowless = 0;
    for (size_t i = g_corpses.size(); i-- > 0;) {
        const Corpse& c = g_corpses[i];
        uint32_t s = c.soldier;
        if (!(Virtual(ctx, s, kVIsDrawEnabled, {}) & 0xFF) || !(Virtual(ctx, s, kVIsVisible, {dc}) & 0xFF)) continue;
        if (!SkinRoom()) {
            skipped++;
            continue;
        }
        // no room left in the shadow casters' list: drawn without its shadow (its on byte cleared for the draw)
        uint8_t shadow_on = R8(s + kShadowOn);
        bool no_shadow = shadow_on && !ShadowRoom(dc);
        if (no_shadow) {
            W8(s + kShadowOn, 0);
            shadowless++;
        }
        Virtual(ctx, s, kVDraw, {dc});
        if (no_shadow) W8(s + kShadowOn, shadow_on);
        if (!c.converted) continue;  // its dropped guns are still in the scene until then
        for (uint32_t i = 0; i < 9; i++) {
            uint32_t w = R32(s + kWeapons + 4 * i);
            if (!w || Attached(s, w)) continue;
            if ((Virtual(ctx, w, kVIsDrawEnabled, {}) & 0xFF) && (Virtual(ctx, w, kVIsVisible, {dc}) & 0xFF))
                Virtual(ctx, w, kVDraw, {dc});
        }
    }
    static uint32_t s_shadowless = 0;
    if ((shadowless != 0) != (s_shadowless != 0))
        CORPSE_LOG("corpses: %u bodies drawn without shadows (shadow list full)", shadowless);
    s_shadowless = shadowless;
    static uint32_t s_skipped = 0;
    if (skipped != s_skipped) CORPSE_LOG("corpses: %u bodies in view not drawn (skinning caches full)", skipped);
    s_skipped = skipped;
}

void Frame(X86Context& ctx) {
    g_count.store(uint32_t(g_corpses.size()), std::memory_order_relaxed);
    if (g_corpses.empty()) return;
    // the limit, or all of them when turned off
    uint32_t limit = Enabled() ? std::clamp(g_max, kMaxLowest, kMaxHighest) : 0;
    uint32_t standing = 0;
    for (const Corpse& c : g_corpses) standing += !c.fading;
    uint32_t fading = uint32_t(g_corpses.size()) - standing;
    while (standing > limit && FadeOldest()) standing--, fading++;
    // the pools the game takes soldiers and weapons from: one body at a time fades while they are low
    if (!fading && (WeaponsFree() < kWeaponsSoft || ObjectsFree() < kObjectsSoft)) FadeOldest();
    while ((WeaponsFree() < kWeaponsHard || ObjectsFree() < kObjectsHard) && FreeOldest(ctx, "pool low")) {}
    // the fades: the draw shows them, the time is ours (bodies are not updated)
    float dt = R8(kPaused) ? 0.0f : framerate::FaderTicks() / 60.0f;
    for (size_t i = 0; i < g_corpses.size();) {
        Corpse& c = g_corpses[i];
        if (!c.fading) {
            i++;
            continue;
        }
        uint32_t s = c.soldier;
        float t = RF(s + kFadeTime) + dt;
        WF(s + kFadeTime, t);
        if (t < RF(s + kFadeLength) || !c.converted) {
            i++;
            continue;
        }
        Corpse gone = c;
        g_corpses.erase(g_corpses.begin() + i);
        Free(ctx, gone);
        CORPSE_LOG("corpses: %08X faded out, %zu left", s, g_corpses.size());
    }
}

void NeedObject(X86Context& ctx) {
    if (!R32(kFactory + 8)) FreeOldest(ctx, "no soldier slot");
}

void NeedWeapon(X86Context& ctx) {
    if (!R32(kWeaponFactory + 0xC)) FreeOldest(ctx, "no weapon");
}

void PoolReady() {
    g_corpses.clear();
    g_dying.clear();
    if (!g_boxes) {
        uint32_t n = std::clamp(g_max, kMaxLowest, kMaxHighest) * 2;  // fading ones past the limit too
        g_boxes = mem::AllocSystem(n * 2 * kBoxSize, 0x10);
        if (g_boxes) g_box_slots = n;
    }
    g_box_used.assign(g_box_slots, 0);
    uint32_t size = R32(kFactory + 0x10);
    if (!g_extra) {
        uint32_t n = std::clamp(g_max, kMaxLowest, kMaxHighest);
        g_extra = mem::AllocSystem(n * size, 0x400);
        if (g_extra) {
            g_extra_count = n;
            g_extra_size = size;
            LOGR("corpses: room for %u more soldiers (%u KB of the system region)", n, n * size / 1024);
        } else {
            LOGR("corpses: no memory for %u more soldiers; bodies take the game's own room", n);
        }
    }
    if (!g_extra || size > g_extra_size) return;
    // on the free list after the game's own, so they are used last
    uint32_t tail = R32(kFactory + 8);
    for (uint32_t i = g_extra_count; i-- > 0;) {
        uint32_t o = g_extra + i * g_extra_size;
        W32(o + 0x2C, i + 1 < g_extra_count ? g_extra + (i + 1) * g_extra_size : 0);
    }
    if (!tail) {
        W32(kFactory + 8, g_extra);
        return;
    }
    while (R32(tail + 0x2C)) tail = R32(tail + 0x2C);
    W32(tail + 0x2C, g_extra);
}

void LevelEnd(X86Context& ctx) {
#if MOHF_DEV
    dev::SceneReset();
#endif
    if (!g_corpses.empty()) LOGR("corpses: %zu bodies at the level's end", g_corpses.size());
    // the bodies go back as their soldiers would have, before the teardown runs (their guns are on the weapon
    // factory's active list); a body whose script is not destroyed yet is still the game's soldier and goes with them
    std::vector<Corpse> bodies;
    bodies.swap(g_corpses);
    for (const Corpse& c : bodies)
        if (c.converted) Free(ctx, c);
    g_dying.clear();
    g_count.store(0, std::memory_order_relaxed);
}

uint32_t Count() { return g_count.load(std::memory_order_relaxed); }

#if MOHF_DEV
void DevGuns(std::vector<DevGun>& out) {
    out.clear();
    if (g_dev_slimming) return;
    for (const Corpse& c : g_corpses) {
        if (!c.converted) continue;
        for (uint32_t i = 0; i < 10; i++) {
            uint32_t w = R32(c.soldier + (i < 9 ? kWeapons + 4 * i : kMmgWeapon));
            if (w) out.push_back({c.soldier, w, Attached(c.soldier, w)});
        }
    }
}
#endif

void SaveState(snapshot::Writer& w) {
    w.Vec(g_dying);
    w.Vec(g_corpses);
    w.Pod(g_extra);
    w.Pod(g_extra_count);
    w.Pod(g_extra_size);
    w.Pod(g_boxes);
    w.Pod(g_box_slots);
    w.Vec(g_box_used);
}

void RestoreState(snapshot::Reader& r) {
    r.Vec(g_dying);
    r.Vec(g_corpses);
    r.Pod(g_extra);
    r.Pod(g_extra_count);
    r.Pod(g_extra_size);
    r.Pod(g_boxes);
    r.Pod(g_box_slots);
    r.Vec(g_box_used);
}

}  // namespace corpses

// the scene's draw (CScene::Draw, 0x72B10), at 0x72BF9: its nodes are drawn, the world's shadows come next (the
// bodies' shadows go into the list they draw from); the draw context is at esp + 0x10
void MohfCorpsesDraw(X86Context& ctx, uint8_t*) { corpses::Draw(ctx, ctx.esp + 0x10); }
