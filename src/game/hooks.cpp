// Hooks for default.xbe. A strong definition replaces the recompiled function at that address; __imp__sub_XXXXXXXX is
// the original.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>
#include <vector>

#include "common/fov.h"
#include "common/widescreen.h"
#include "common/kbm.h"
#include "common/menu_mouse.h"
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

// The mouse in menus (src/common/menu_mouse.cpp, docs/menu_mouse.md).
// IStudio's input for a frame (thiscall, ecx = the IStudio): the controllers' buttons to studio events, then the
// pointer's own events for the same studio
X86_EXTERN_FUNC(__imp__sub_00051690);
X86_FUNC(sub_00051690) {
    uint32_t studio = ctx.ecx;
    __imp__sub_00051690(ctx, base);
    menumouse::StudioInput(ctx, studio);
}

// the studio's transform callback (action, transform), cdecl: 1 begins a control's drawing, 2 ends it; the pointer
// learns which control the text it prints belongs to
X86_EXTERN_FUNC(__imp__sub_00051C10);
X86_FUNC(sub_00051C10) {
    uint32_t action, transform;
    std::memcpy(&action, base + ctx.esp + 4, 4);
    std::memcpy(&transform, base + ctx.esp + 8, 4);
    menumouse::Transform(action, transform);
    __imp__sub_00051C10(ctx, base);
}

// a font prints a string (thiscall, ecx = the font; x, y, text): where menu text lands on the screen; after QUIT on the
// pause page, the OPTIONS added beside it
X86_EXTERN_FUNC(__imp__sub_00045AC0);
X86_FUNC(sub_00045AC0) {
    float x, y;
    uint32_t font = ctx.ecx, text;
    std::memcpy(&x, base + ctx.esp + 4, 4);
    std::memcpy(&y, base + ctx.esp + 8, 4);
    std::memcpy(&text, base + ctx.esp + 12, 4);
    menumouse::TextPrinted(ctx, font, x, y, text);
    ctx.ecx = font;
    __imp__sub_00045AC0(ctx, base);
    menumouse::TextDone(ctx, font, x, y, text);
}

// Frame pacing (docs/PLAN.md, M9). Each present (0xA9690) cleared a flag and spun until the game's vertical blank
// callback (0xA9590, from 0x9A890) set it, then swapped; the frame clock (0xA96C0) then counted the blanks since its
// last call. The runtime raises guest blanks from its own 60 Hz thread and paces presents (app::Pace) on another 60 Hz
// clock. Presents land just after a blank, so the pacer wakes about when the next one is raised: a light frame (the
// pause screen) then cleared the flag just after that blank and waited for the one after, a steady 30 FPS. So the
// present no longer waits for a blank (the runtime paces it), and the frame clock counts 60ths of a second of real
// time between its calls, the remainder carried, so a 60 FPS frame is always exactly one tick. It never returns 0:
// a frame shorter than half a tick waits for it, which keeps the game at 60 or less, as the blank wait did.
namespace {

constexpr uint32_t kKickOff = 0xDF8C0;      // D3D: kick the push buffer to the GPU
constexpr uint32_t kSwap = 0x9AFC0;         // thiscall, ecx = the display object 0x2EAA00
constexpr uint32_t kDisplay = 0x2EAA00;
constexpr uint32_t kBlankCount = 0x2EAA84;  // blanks counted by the callback
constexpr uint32_t kBlankSeen = 0x2EAA88;   // the count at the clock's last call
constexpr uint32_t kTicksTotal = 0x2FC2E0;  // every tick so far
constexpr uint32_t kTicksTo = 0x458C0;      // (float ticks), cdecl: hands the frame's ticks on

uint32_t FrameTicks() {
    using clock = std::chrono::steady_clock;
    static clock::time_point last = clock::now();
    static double carry = 0;
    auto now = clock::now();
    double ticks = carry + std::chrono::duration<double>(now - last).count() * 60.0;
    if (ticks < 0.5) {  // under half a tick: wait for it
        auto until = now + std::chrono::duration_cast<clock::duration>(std::chrono::duration<double>((0.5 - ticks) / 60.0));
        while (clock::now() + std::chrono::milliseconds(2) < until)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        while (clock::now() < until) std::this_thread::yield();
        now = clock::now();
        ticks = carry + std::chrono::duration<double>(now - last).count() * 60.0;
    }
    last = now;
    uint32_t n = uint32_t(std::max(1.0, std::floor(ticks + 0.5)));
    carry = std::clamp(ticks - n, -0.5, 0.5);
    return n;
}

}  // namespace

// present: kick, swap, kick (as 0xA9690 does, without its wait for a blank)
X86_FUNC(sub_000A9690) {
    ::kernel::CallGuest(ctx, kKickOff, {});
    uint32_t ecx = ctx.ecx;
    ctx.ecx = kDisplay;
    ::kernel::CallGuest(ctx, kSwap, {});
    ctx.ecx = ecx;
    ::kernel::CallGuest(ctx, kKickOff, {});
    ::kernel::Return(ctx, 0, 0);
}

// the frame clock: ticks (60ths of a second) since its last call, as 0xA96C0 returns them
X86_FUNC(sub_000A96C0) {
    uint32_t n = FrameTicks();
    ::kernel::W32(kBlankSeen, ::kernel::R32(kBlankCount));
    ::kernel::W32(kTicksTotal, ::kernel::R32(kTicksTotal) + n);
    float f = float(n);
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    ::kernel::CallGuest(ctx, kTicksTo, {bits});
    ::kernel::Return(ctx, n, 0);
}

// Automatic weapons fire again at once on a new pull of the trigger (docs/input.md, "Firing"). The player's script
// (level data, class "player") leaves its firing state 8 only after the fire animation's end (script event 26).
// While the trigger is held, each "weapon ready" event (21) re-enters state 8, which starts the fire animation again
// from its first frame and fires. Pulled again after a release, the trigger only sets the script's "held" flag, and the
// shot waits for the old animation to end. So on a new pull, when the weapon is ready again (its refire timer has run
// out), send the script the event 21 a held trigger would have had: state 8 is entered afresh, the fire animation
// restarts from the beginning, and the weapon's own timer still sets the rate of fire.
namespace {

constexpr uint32_t kBSObjectTriggerEvent = 0x2E850;  // (object, event, data, sender, immediate), cdecl
constexpr uint32_t kEventFire = 16, kEventWeaponReady = 21, kEventRelease = 148;
constexpr uint32_t kEventNextWeapon = 18, kEventPrevWeapon = 19;  // actions 0x13 / 0x14 (0x63B2B)
constexpr uint16_t kStateFiring = 8;
constexpr uint32_t kPlayers = 0x2FC188 + 8, kPlayerCount = 0x147C94;
// player
constexpr uint32_t kScript = 0x3E0;       // its script object: +4 threads (0x20 each), thread +0x1C the state
constexpr uint32_t kFlagsE6 = 0x4E6;      // 1: on a mounted gun, 2: looking through a scope
constexpr uint32_t kPort = 0x750;         // controller port
constexpr uint32_t kWeaponIndex = 0x568;  // -1 for none
constexpr uint32_t kWeapons = 0x56C;      // player weapon objects; +0x34F4 the weapon
// weapon
constexpr uint32_t kLoaded = 0x2D2;     // int16, rounds in the clip
constexpr uint32_t kFireTimer = 0x2D4;  // counts down to the next shot
constexpr uint32_t kWeaponFlags = 0x2EC;  // 1: reloading
constexpr uint32_t kWeaponType = 0x2E4;   // 20 Thompson, 21 MP40, 24 StG 44, 25 BAR

template <typename T> T Read(uint8_t* base, uint32_t va) {
    T v;
    std::memcpy(&v, base + va, sizeof v);
    return v;
}

template <typename T> void Write(uint8_t* base, uint32_t va, T v) { std::memcpy(base + va, &v, sizeof v); }

bool g_released[4] = {true, true, true, true};  // by player slot: the last trigger event was a release

// the player list's slot whose script object this is, or -1
int PlayerOf(uint8_t* base, uint32_t object, uint32_t& player) {
    uint32_t count = std::min(Read<uint32_t>(base, kPlayerCount), 4u);
    for (uint32_t i = 0; i < count; i++) {
        player = Read<uint32_t>(base, kPlayers + i * 4);
        if (player && Read<uint32_t>(base, player + kScript) == object) return int(i);
    }
    return -1;
}

bool Automatic(uint32_t type) { return type == 20 || type == 21 || type == 24 || type == 25; }

// the weapon is an automatic one in hand, loaded and ready to fire, and the script is in its firing state
bool ReadyToRefire(uint8_t* base, uint32_t player, uint32_t object) {
    if (Read<uint8_t>(base, player + kFlagsE6) & 1) return false;
    int32_t index = Read<int32_t>(base, player + kWeaponIndex);
    if (index < 0 || index >= 45) return false;
    uint32_t held = Read<uint32_t>(base, player + kWeapons + uint32_t(index) * 4);
    uint32_t weapon = held ? Read<uint32_t>(base, held + 0x34F4) : 0;
    if (!weapon || !Automatic(Read<uint32_t>(base, weapon + kWeaponType))) return false;
    if (Read<int16_t>(base, weapon + kLoaded) <= 0 || (Read<uint8_t>(base, weapon + kWeaponFlags) & 1)) return false;
    if (Read<float>(base, weapon + kFireTimer) > 0.0f) return false;  // the weapon sends event 21 itself when it runs out
    uint32_t threads = Read<uint32_t>(base, object + 4);
    return threads && Read<uint16_t>(base, threads + 0x1C) == kStateFiring;
}

// Weapon keys (docs/input.md, "Weapon keys"): a key per category selects its weapon. The player's weapon slots are
// their weapon types (0x5C850 CycleWeapon walks the 45 slots at +0x56C; GetPlayerAmmo indexes them by type). The
// switch goes the way the wheel's does, so the script's put-away and draw animations play: the key sends the script
// next weapon (18), which leads to state 13 calling CycleWeapon(1, -1), and the CycleWeapon override below makes
// that call take the chosen slot instead of the next one.
constexpr uint32_t kCycleWeaponSlots = 45;
constexpr uint32_t kSelectable = 0x3556;  // player weapon flags, 4: selectable (0x64EE0); grenades by their rounds
constexpr uint32_t kReserve = 0x2D0;      // int16, the weapon's rounds past the clip
constexpr uint16_t kStateSwitchFirst = 11, kStateSwitchLast = 13;  // put away (11, 12), draw (13)
// by category, in the order a second press goes through them; slot 37 (a scripted item) is in none
const std::vector<int> kCategories[4] = {
    {14, 15, 16, 20, 21, 24, 25, 29},  // M1 Garand, Springfield, Gewehr 43, Thompson, MP40, StG 44, BAR, shotgun
    {6, 7, 8},                         // Colt .45, Walther P38, silenced pistol
    {30, 32},                          // bazooka, Panzerschreck
    {33, 34},                          // grenades
};

struct Pending {
    uint32_t player = 0;
    int slot = -1;   // the slot CycleWeapon is to take
    int frames = 0;  // since the key; dropped when the script did not start the switch
} g_pending;
int g_last[4] = {-1, -1, -1, -1};  // the local player's last weapon of each category

bool Selectable(uint8_t* base, uint32_t player, int slot) {
    uint32_t held = Read<uint32_t>(base, player + kWeapons + uint32_t(slot) * 4);
    uint32_t weapon = held ? Read<uint32_t>(base, held + 0x34F4) : 0;
    if (!weapon) return false;
    uint32_t type = Read<uint32_t>(base, weapon + kWeaponType);
    if (type == 33 || type == 34)  // grenades
        return Read<int16_t>(base, weapon + kLoaded) + Read<int16_t>(base, weapon + kReserve) != 0;
    return (Read<uint8_t>(base, held + kSelectable) & 4) != 0;
}

int CategoryOf(int slot) {
    for (int c = 0; c < 4; c++)
        if (std::find(kCategories[c].begin(), kCategories[c].end(), slot) != kCategories[c].end()) return c;
    return -1;
}

// the slot a category's key takes: from one of its weapons the next one of it, else the one last held, else the first
int Choose(uint8_t* base, uint32_t player, int category, int current) {
    const std::vector<int>& slots = kCategories[category];
    int n = int(slots.size());
    auto at = std::find(slots.begin(), slots.end(), current);
    if (at != slots.end()) {
        int i = int(at - slots.begin());
        for (int k = 1; k < n; k++)
            if (Selectable(base, player, slots[(i + k) % n])) return slots[(i + k) % n];
        return -1;
    }
    if (g_last[category] >= 0 && Selectable(base, player, g_last[category])) return g_last[category];
    for (int slot : slots)
        if (Selectable(base, player, slot)) return slot;
    return -1;
}

// each frame of the local player's script (its trigger events, 16 or 148): the weapon keys
void WeaponKeys(X86Context& ctx, uint8_t* base, uint32_t player, uint32_t object) {
    if (Read<uint32_t>(base, player + kPort) != 0) return;  // the keyboard is port 1
    int category = kbm::TakeWeaponCategory() - 1;  // every frame, so that it sees each press once
    int current = Read<int32_t>(base, player + kWeaponIndex);
    if (current >= 0 && current < int(kCycleWeaponSlots) && CategoryOf(current) >= 0)
        g_last[CategoryOf(current)] = current;
    uint32_t threads = Read<uint32_t>(base, object + 4);
    uint16_t state = threads ? Read<uint16_t>(base, threads + 0x1C) : 0;
    if (g_pending.slot >= 0 && ++g_pending.frames > 2 && (state < kStateSwitchFirst || state > kStateSwitchLast))
        g_pending.slot = -1;  // the script refused the switch (busy, on a ladder, a scripted weapon)
    if (category < 0 || (Read<uint8_t>(base, player + kFlagsE6) & 3)) return;  // none on a mounted gun or scoped
    int slot = Choose(base, player, category, current);
    if (slot < 0 || slot == current) return;
    g_pending = {player, slot, 0};
    ::kernel::CallGuest(ctx, kBSObjectTriggerEvent, {object, kEventNextWeapon, 0, 0, 0});  // as the game sends it
}

}  // namespace

// CycleWeapon(direction, only slot or -1), thiscall: a pending weapon key takes the next-weapon cycle to its slot
X86_EXTERN_FUNC(__imp__sub_0005C850);
X86_FUNC(sub_0005C850) {
    if (g_pending.slot >= 0 && ctx.ecx == g_pending.player && Read<int32_t>(base, ctx.esp + 8) < 0) {
        static bool told;
        if (!told) {
            told = true;
            LOGI("weapon keys: switching to slot %d", g_pending.slot);
        }
        Write<int32_t>(base, ctx.esp + 8, g_pending.slot);
        g_pending.slot = -1;
    }
    __imp__sub_0005C850(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_0002E850);
X86_FUNC(sub_0002E850) {
    uint32_t object = Read<uint32_t>(base, ctx.esp + 4);
    uint32_t event = Read<uint16_t>(base, ctx.esp + 8);
    uint32_t player = 0;
    // no weapon change while looking through a scope: the wheel zooms it then (src/common/mouse_look.cpp)
    if ((event == kEventNextWeapon || event == kEventPrevWeapon) && PlayerOf(base, object, player) >= 0 &&
        (Read<uint8_t>(base, player + kFlagsE6) & 2)) {
        ::kernel::Return(ctx, 0, 0);  // not handled; cdecl, the caller pops the arguments
        return;
    }
    __imp__sub_0002E850(ctx, base);
    if (event != kEventFire && event != kEventRelease) return;
    int i = PlayerOf(base, object, player);
    if (i < 0) return;
    bool pulled = event == kEventFire && g_released[i];
    g_released[i] = event == kEventRelease;
    if (pulled && ReadyToRefire(base, player, object)) {
        static bool told;
        if (!told) {
            told = true;
            LOGI("refire: player %d pulled the trigger again; the automatic weapon fires without waiting", i);
        }
        ::kernel::CallGuest(ctx, kBSObjectTriggerEvent, {object, kEventWeaponReady, 0, 0, 1});  // keeps eax
    }
    WeaponKeys(ctx, base, player, object);
}

// Field of view (src/common/fov.cpp, docs/input.md). The camera's view setter (thiscall, ecx = the camera; horizontal
// and vertical half-angles in radians) is called every frame for each player's camera (player +0x7C0) from the
// player's +0x538: by the player update (0x64171) and the camera loop (0x44287, the vertical halved in split screen),
// and for the main camera 0x2FBEA0 from player 1's (0x4436C). Only those calls take the fov setting; the vertical
// keeps the game's own proportion to the horizontal (in tangents).
// Widescreen (src/common/widescreen.cpp, docs/widescreen.md): every call (those and the level start's resets) then
// has its horizontal tangent widened to the shown frame, the vertical kept. The projection (0x42A20 -> 0x53A80) and
// the view frustum (0x42A80) are built from the two tangents each on its own, so that is the whole of Hor+.
X86_EXTERN_FUNC(__imp__sub_00042790);
X86_FUNC(sub_00042790) {
    uint32_t from = Read<uint32_t>(base, ctx.esp);
    bool player = from == 0x64176 || from == 0x4428C || from == 0x44371;
    if (player) widescreen::CameraSet();
    float h = Read<float>(base, ctx.esp + 4), v = Read<float>(base, ctx.esp + 8);
    float th = std::tan(h), tv = std::tan(v);
    if (th > 0.0f && tv > 0.0f) {
        float view = th;
        if (player && fov::Degrees() != fov::kDefault) {
            view = fov::ViewTan(h * (180.0f / 3.14159265f));
            Write<float>(base, ctx.esp + 8, std::atan(view * tv / th));
        }
        float widen = widescreen::Widen();
        if (view != th || widen != 1.0f) Write<float>(base, ctx.esp + 4, std::atan(view * widen));
    }
    __imp__sub_00042790(ctx, base);
}

// Near plane (widescreen and fov, docs/widescreen.md). A camera's near distance (+0x24, far +0x28) is read by its
// projection build (0x42A20, thiscall on the camera) and its view frustum (CFrustum::Set 0x42A80, thiscall on the
// frustum, the camera its first argument). The near plane's sides reach out near x tan(half-angle): wider than the
// game's own view (35 / 26.25 degrees) they passed the player's distance from a wall beside him, and the wall was
// cut away. While a camera's view is wider than that, both builds get the near distance pulled in so the plane is
// never wider or taller than the original; the game's own value is put back after. The host depth buffer is a
// reversed 32-bit float, so the closer plane costs no visible precision. Narrower views (aiming, scopes) keep it.
namespace {
constexpr uint32_t kCamNear = 0x24, kCamTanH = 0x2C, kCamTanV = 0x30;
float NearScale(uint8_t* base, uint32_t camera) {
    float th = Read<float>(base, camera + kCamTanH), tv = Read<float>(base, camera + kCamTanV);
    if (!(th > 0.0f) || !(tv > 0.0f)) return 1.0f;
    constexpr float kTanH = 0.70020754f, kTanV = 0.49314543f;  // tan 35, tan 26.25
    return std::min(1.0f, std::min(kTanH / th, kTanV / tv));
}
// runs a build with the camera's near distance scaled, then puts the game's back
template <typename F>
void WithNear(uint8_t* base, uint32_t camera, F build) {
    float scale = camera ? NearScale(base, camera) : 1.0f;
    if (scale >= 1.0f) return build();
    float near = Read<float>(base, camera + kCamNear);
    Write<float>(base, camera + kCamNear, near * scale);
    build();
    Write<float>(base, camera + kCamNear, near);
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00042A20);
X86_FUNC(sub_00042A20) {
    WithNear(base, ctx.ecx, [&] { __imp__sub_00042A20(ctx, base); });
}

X86_EXTERN_FUNC(__imp__sub_00042A80);
X86_FUNC(sub_00042A80) {
    WithNear(base, Read<uint32_t>(base, ctx.esp + 4), [&] { __imp__sub_00042A80(ctx, base); });
}

// The weapon model's projection (widescreen): the first-person weapon is drawn with its own view angle (0x649CC),
// made into a matrix by 0x53A80 (thiscall, ecx = the matrix; tangents of the horizontal and vertical half-angles, then
// near and far) from 0x64D68 and, in split screen, 0x64DBC. Its horizontal tangent is widened as the camera's, so the
// gun keeps its shape and place on the wide frame.
X86_EXTERN_FUNC(__imp__sub_00053A80);
X86_FUNC(sub_00053A80) {
    uint32_t from = Read<uint32_t>(base, ctx.esp);
    if (from == 0x64D6D || from == 0x64DC1) {
        float widen = widescreen::Widen();
        if (widen != 1.0f) Write<float>(base, ctx.esp + 4, Read<float>(base, ctx.esp + 4) * widen);
    }
    __imp__sub_00053A80(ctx, base);
}

// The sky box (CSkyBox::Draw, thiscall, the draw context): it draws a face only when the camera's forward vector points
// toward it, dot(forward, normal) > 0 (normals at 0x147970, read only here). That holds while the view's corners stay
// within 45 degrees of its centre (about 41 at the game's 70); a wider fov let faces in view be skipped, and the clear
// colour showed through (also at 16:9 widescreen with the game's 70). While it runs, each normal becomes n + sin(a) * forward, a being the angle from the view's
// centre to its corner: the game's own test is then dot(forward, n) > -sin(a), true for every face that can be seen.
X86_EXTERN_FUNC(__imp__sub_00065E70);
X86_FUNC(sub_00065E70) {
    constexpr uint32_t kNormals = 0x147970;     // six, 16 bytes apart
    constexpr uint32_t kGetForward = 0x59DB0;   // CCamera::GetForward (vtable 0x12F628, +0x40): camera +0x50
    uint32_t context = Read<uint32_t>(base, ctx.esp + 4);
    uint32_t camera = context ? Read<uint32_t>(base, context + 0xD4) : 0;
    float saved[6][3];
    bool widened = false;
    if (camera && (fov::Degrees() != fov::kDefault || widescreen::Widen() != 1.0f) &&
        Read<uint32_t>(base, Read<uint32_t>(base, camera) + 0x40) == kGetForward) {
        float f[3] = {Read<float>(base, camera + 0x50), Read<float>(base, camera + 0x54),
                      Read<float>(base, camera + 0x58)};
        float len = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
        float th = Read<float>(base, camera + 0x2C), tv = Read<float>(base, camera + 0x30);
        if (len > 0.0f && th > 0.0f && tv > 0.0f) {
            float s = std::sin(std::atan(std::sqrt(th * th + tv * tv))) + 0.01f;
            for (int i = 0; i < 6; i++)
                for (int k = 0; k < 3; k++) {
                    uint32_t va = kNormals + i * 16 + k * 4;
                    saved[i][k] = Read<float>(base, va);
                    Write<float>(base, va, saved[i][k] + s * f[k] / len);
                }
            widened = true;
        }
    }
    __imp__sub_00065E70(ctx, base);
    if (widened)
        for (int i = 0; i < 6; i++)
            for (int k = 0; k < 3; k++) Write<float>(base, kNormals + i * 16 + k * 4, saved[i][k]);
}
