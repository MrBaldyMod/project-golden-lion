// Hooks for default.xbe. A strong definition replaces the recompiled function at that address; __imp__sub_XXXXXXXX is
// the original.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

#include "common/auto_load.h"
#include "common/blood.h"
#include "common/corpses.h"
#include "common/decals.h"
#include "common/fov.h"
#include "common/frame_rate.h"
#include "common/widescreen.h"
#include "common/kbm.h"
#include "common/level_stats.h"
#include "common/lighting.h"
#include "common/menu_mouse.h"
#include "common/movie_subtitles.h"
#include "common/movies.h"
#include "common/pc_menu.h"
#include "common/quick_save.h"
#include "common/subtitles.h"
#include "xdk/hle.h"
#if MOHF_DEV
#include "dev/dev.h"  // the scene check (src/dev/scene_check.cpp)
#endif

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
    autoload::Frame(ctx);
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

// a sound starts (cdecl, one argument: the request record): the pointer's browse steps hold back all but the last
// step's sounds (menu_mouse.cpp); a held sound returns -1, as a failed start does
X86_EXTERN_FUNC(__imp__sub_0007F780);
X86_FUNC(sub_0007F780) {
    uint32_t record;
    std::memcpy(&record, base + ctx.esp + 4, 4);
    if (menumouse::SoundStart(record)) return ::kernel::Return(ctx, 0xFFFFFFFFu, 0);
    __imp__sub_0007F780(ctx, base);
}

// the screen fade's colour (thiscall on 0x2FC0C0): the call from 0xA90F5 is the last step of a level's setup, just
// before the level loop's first gameplay frame (0xA9103); the start of a level for subtitles.cpp
X86_EXTERN_FUNC(__imp__sub_000A9730);
X86_FUNC(sub_000A9730) {
    if (::kernel::R32(ctx.esp) == 0xA90FA) subtitles::LevelStarting();
    __imp__sub_000A9730(ctx, base);
}

// the sound library plays a bank sample (cdecl: bank handle, sample index, parameters; from the AEMS player
// component and the game): a few voice lines are refused at a level's start (subtitles.cpp), as a missing bank is
X86_EXTERN_FUNC(__imp__sub_000BF090);
X86_FUNC(sub_000BF090) {
    if (subtitles::MutedSample(::kernel::R32(ctx.esp + 4), ::kernel::R32(ctx.esp + 8)))
        return ::kernel::Return(ctx, 0xFFFFFFF8u, 0);
    __imp__sub_000BF090(ctx, base);
}

// the sound library's user data callback (_userdata_client; cdecl, one argument: type, data, size): a starting
// sample's subtitle block. The game shows the line for its language; lines spoken in English have no English text,
// so those get ours (src/common/subtitles.cpp, docs/subtitles.md)
X86_EXTERN_FUNC(__imp__sub_0007FCB0);
X86_FUNC(sub_0007FCB0) {
    uint32_t args = ::kernel::R32(ctx.esp + 4);
    __imp__sub_0007FCB0(ctx, base);
    uint32_t eax = ctx.eax;
    subtitles::Delivered(ctx, args);
    ctx.eax = eax;
}

// Frame pacing (docs/PLAN.md, M9; docs/frame_rate.md). Each present (0xA9690) cleared a flag and spun until the
// game's vertical blank callback (0xA9590, from 0x9A890) set it, then swapped; the frame clock (0xA96C0) then counted
// the blanks since its last call. The runtime raises guest blanks from its own 60 Hz thread and paces presents
// (app::Pace) on another clock, so a light frame (the pause screen) waited for a second blank: 30 FPS. So the present
// no longer waits for a blank (the runtime paces it), and the frame clock counts real time (src/common/frame_rate.cpp):
// whole 60ths of a second at a limit of 30 or 60 and outside play, the real time as a fractional delta in play above 60.
namespace {

constexpr uint32_t kKickOff = 0xDF8C0;      // D3D: kick the push buffer to the GPU
constexpr uint32_t kSwap = 0x9AFC0;         // thiscall, ecx = the display object 0x2EAA00
constexpr uint32_t kDisplay = 0x2EAA00;
constexpr uint32_t kBlankCount = 0x2EAA84;  // blanks counted by the callback
constexpr uint32_t kBlankSeen = 0x2EAA88;   // the count at the clock's last call
constexpr uint32_t kTicksTotal = 0x2FC2E0;  // every tick so far
constexpr uint32_t kTicksTo = 0x458C0;      // (float ticks), cdecl: hands the frame's ticks on (the fader)

}  // namespace

// present: kick, swap, kick (as 0xA9690 does, without its wait for a blank); menus are held at 60 FPS
X86_FUNC(sub_000A9690) {
    framerate::Presenting();
    subtitles::Present();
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
    uint32_t n = framerate::ClockTicks();
    ::kernel::W32(kBlankSeen, ::kernel::R32(kBlankCount));
    ::kernel::W32(kTicksTotal, ::kernel::R32(kTicksTotal) + n);
    float f = framerate::FaderTicks();
    uint32_t bits;
    std::memcpy(&bits, &f, 4);
    ::kernel::CallGuest(ctx, kTicksTo, {bits});
    ::kernel::Return(ctx, n, 0);
}

// the gameplay frame (the decomp's GameLoop), called once a frame from the boot function's level loop (0xA9103), paused
// too: its entry is where a quick save is taken and put back (src/common/quick_save.h), the host's call chain being the
// same there every frame. Above 60 FPS its delta is the frame's real time, not whole ticks
X86_EXTERN_FUNC(__imp__sub_000A8230);
X86_FUNC(sub_000A8230) {
    quicksave::Frame(ctx, reinterpret_cast<const void*>(&sub_000A8230));
    framerate::GameFrame(base);
    subtitles::GameFrame();
#if MOHF_DEV
    dev::SceneCheck("the frame's start");
#endif
    __imp__sub_000A8230(ctx, base);
    uint32_t eax = ctx.eax;
#if MOHF_DEV
    dev::SceneCheck("the game's frame");
#endif
    blood::Frame(ctx);    // the scripts have taken this frame's hits: fatal head shots get the blood cloud
    lighting::GameFrame(ctx);  // the game's lights as this frame left them, for our lighting pass
    corpses::Frame(ctx);  // bodies past the limit fade out
    levelstats::Frame();  // health and kills for the level stats display
#if MOHF_DEV
    dev::SceneCheck("the bodies' frame");
#endif
    ctx.eax = eax;
}

// an animation channel's blend weight (the decomp's AnimWgtProcess; cdecl (weight, frames)): steps it while
// i < frames, so at least once a frame however short the frame. Above 60 FPS blends ended early: soldiers snapped from
// standing to crouching, the first-person weapon's animations were cut short. In fine frames it gets whole steps with
// the weight's remainder carried, one a tick as on the console. The channel update ends a channel whose weight is
// still under 1e-7 after this (a fade out done), so a weight fading in from 0 takes its first step at once, borrowed
// from the ticks to come; without that every fading-in animation ended on its first frame (soldiers in their bind pose)
X86_EXTERN_FUNC(__imp__sub_00039FD0);
X86_FUNC(sub_00039FD0) {
    if (!framerate::Fine()) return __imp__sub_00039FD0(ctx, base);
    uint32_t weight = ::kernel::R32(ctx.esp + 4), arg = ctx.esp + 8, frames_bits = ::kernel::R32(arg);
    float frames, value;
    std::memcpy(&frames, &frames_bits, 4);
    uint32_t value_bits = ::kernel::R32(weight);  // +0 the weight, +8 its type (0 constant)
    std::memcpy(&value, &value_bits, 4);
    uint64_t key = framerate::Key(framerate::kWeight, weight);
    uint32_t n = framerate::Whole(key, frames);
    if (!n && frames > 0 && value < 1e-7f && ::kernel::R32(weight + 8) != 0) {
        framerate::Borrow(key);
        n = 1;
    }
    if (!n) return ::kernel::Return(ctx, ctx.eax, 0);
    float whole = float(n);
    uint32_t bits;
    std::memcpy(&bits, &whole, 4);
    ::kernel::W32(arg, bits);
    __imp__sub_00039FD0(ctx, base);
    ::kernel::W32(arg, frames_bits);
}

// the typed mission text's stamps (landmark, time; cdecl (delta)): one character every 3 ticks at any frame rate
X86_EXTERN_FUNC(__imp__sub_00087C30);
X86_FUNC(sub_00087C30) { framerate::TypeStamp(ctx, base, framerate::kLandmark, 0x2EB018, __imp__sub_00087C30); }
X86_EXTERN_FUNC(__imp__sub_00087DE0);
X86_FUNC(sub_00087DE0) { framerate::TypeStamp(ctx, base, framerate::kTimeStamp, 0x2EB024, __imp__sub_00087DE0); }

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

// each frame of the local player's controller (0x61B70 override below): the weapon keys. Not from the trigger events:
// the game sends release (148) only while the last trigger value (+0x740) is not 0, which only a pull sets, so before
// the first shot of a level the script gets neither 16 nor 148 in a frame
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
    blood::ScriptEvent(object, event, Read<uint32_t>(base, ctx.esp + 12));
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
}

// the player controller (vtable method, thiscall (delta), ret 4), each frame for each player: the weapon keys after it
X86_EXTERN_FUNC(__imp__sub_00061B70);
X86_FUNC(sub_00061B70) {
    uint32_t player = ctx.ecx;
    __imp__sub_00061B70(ctx, base);
    uint32_t object = Read<uint32_t>(base, player + kScript);
    if (!object) return;
    uint32_t eax = ctx.eax;
    WeaponKeys(ctx, base, player, object);
    ctx.eax = eax;
}

// Field of view (src/common/fov.cpp, docs/input.md). The camera's view setter (thiscall, ecx = the camera; horizontal
// and vertical half-angles in radians) is called every frame for each player's camera (player +0x7C0) from the
// player's +0x538: by the player update (0x64171) and the camera loop (0x44287, the vertical halved in split screen),
// and for the main camera 0x2FBEA0 from player 1's (0x4436C). Only those calls take the fov setting; the vertical
// keeps the game's own proportion to the horizontal (in tangents).
// Widescreen (src/common/widescreen.cpp, docs/widescreen.md): every call (those and the level start's resets) then
// has its horizontal tangent widened to the shown frame, the vertical kept. The projection (0x42A20 -> 0x53A80) and
// the view frustum (0x42A80) are built from the two tangents each on its own, so that is the whole of Hor+.
// Model detail (docs/input.md, "Field of view"). The soldier model draw 0x37890 (thiscall; its first argument the draw
// context, whose +0xC8 is the camera's projection at camera +0xC0) picks the full head (face morphs) or the plain one
// by a 0.2 wide sideways segment at the model's position, projected: full detail while its squared screen width is over
// [0x143DEC] (0.0004, read only there; byte 0x2F5444). A wider view than the game's shrinks that width, so the plain
// head (modelled a little lower) showed nearer than on a console. Each camera's own tangent is kept here when the
// setter runs, and the draw scales the threshold by (game's / shown)^2 for its camera: the switch is where it was.
namespace {
struct CameraTan {
    uint32_t camera;
    float game;  // the horizontal tangent the game asked for
};
CameraTan g_camera_tans[8] = {};

void KeepGameTan(uint32_t camera, float game) {
    CameraTan* free_slot = nullptr;
    for (CameraTan& c : g_camera_tans) {
        if (c.camera == camera) {
            c.game = game;
            return;
        }
        if (!c.camera && !free_slot) free_slot = &c;
    }
    if (free_slot) *free_slot = {camera, game};
}

// fixed_fov (fov.h): the fov a player camera's call shows. A cutscene is a scene where the player has no control of
// the view: the player update reads the look actions only while +0x4E6 bit 0x80 is set (0x630C7, 0x6243E). It is
// cleared when a script attaches the player to a prop with the weapon hidden (AttachPlayerToProp 0x23D10; the D-Day
// boat ride) and set again by the detach (0x5957F), and also cleared by the death sequence (0x60A50), which sets
// +0x4E7 bit 2 (dead) as well: the death view keeps the setting. The letterbox (DisplayLetterbox 0x211A0, player 1's
// byte +0x11E8) counts too. A mounted gun is +0x4E6 bit 1. The calls from 0x64176 / 0x4428C set the player's own
// camera (player +0x7C0); the main camera's (0x44371) follows player 1.
constexpr uint32_t kLetterbox = 0x11E8, kPlayerCamera = 0x7C0, kFlagsE7 = 0x4E7;
constexpr uint8_t kMounted = 1, kHasControl = 0x80, kDead = 2;
float FovShown(uint8_t* base, uint32_t from, uint32_t camera) {
    uint32_t first = Read<int32_t>(base, kPlayerCount) > 0 ? Read<uint32_t>(base, kPlayers) : 0;
    uint32_t player = from == 0x44371 ? first : camera - kPlayerCamera;
    if (!player) return float(fov::Degrees());
    uint8_t flags = Read<uint8_t>(base, player + kFlagsE6);
    bool dead = Read<uint8_t>(base, player + kFlagsE7) & kDead;
    bool cutscene = (!(flags & kHasControl) && !dead) || (first && Read<uint8_t>(base, first + kLetterbox));
    bool mounted = flags & kMounted;
#if MOHF_DEV
    static uint8_t told = 0xFF;
    uint8_t state = uint8_t(cutscene) | uint8_t(mounted) << 1 | uint8_t(dead) << 2;
    if (player == first && state != told) {
        told = state;
        LOGR("fixed fov: cutscene %d mounted %d dead %d (flags %02X)", cutscene, mounted, dead, flags);
    }
#endif
    return fov::Shown(player, cutscene, mounted);
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00037890);
X86_FUNC(sub_00037890) {
    constexpr uint32_t kThreshold = 0x143DEC, kCamProjection = 0xC0, kCamTanH = 0x2C;
    constexpr float kGameThreshold = 0.0004f;
    uint32_t context = Read<uint32_t>(base, ctx.esp + 4);
    uint32_t projection = context ? Read<uint32_t>(base, context + 0xC8) : 0;
    uint32_t camera = projection >= kCamProjection ? projection - kCamProjection : 0;
    float ratio = 1.0f;
    [[maybe_unused]] bool known = false;
    for (const CameraTan& c : g_camera_tans) {
        if (camera && c.camera == camera) {
            float shown = Read<float>(base, camera + kCamTanH);
            if (shown > 0.0f && c.game > 0.0f) ratio = c.game / shown;
            known = true;
            break;
        }
    }
#if MOHF_DEV
    static bool told = false;
    if (!known && !told) {
        told = true;
        LOGR("model detail: draw context %08X's projection %08X is no known camera's, threshold left", context,
             projection);
    }
#endif
    if (ratio == 1.0f) return __imp__sub_00037890(ctx, base);
    Write<float>(base, kThreshold, kGameThreshold * ratio * ratio);
    __imp__sub_00037890(ctx, base);
    Write<float>(base, kThreshold, kGameThreshold);
}

X86_EXTERN_FUNC(__imp__sub_00042790);
X86_FUNC(sub_00042790) {
    KeepGameTan(ctx.ecx, std::tan(Read<float>(base, ctx.esp + 4)));
    uint32_t from = Read<uint32_t>(base, ctx.esp);
    bool player = from == 0x64176 || from == 0x4428C || from == 0x44371;
    if (player) widescreen::CameraSet();
    float h = Read<float>(base, ctx.esp + 4), v = Read<float>(base, ctx.esp + 8);
    float th = std::tan(h), tv = std::tan(v);
    if (th > 0.0f && tv > 0.0f) {
        float view = th;
        float shown = player ? FovShown(base, from, ctx.ecx) : float(fov::kDefault);
        if (shown != float(fov::kDefault)) {
            view = fov::ViewTan(h * (180.0f / 3.14159265f), shown);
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

// Bullet decals (src/common/decals.cpp, docs/blood.md): a decal bin's draw (thiscall, ecx = the bin; two arguments)
// drew each decal with its own DrawVerticesUP; it now draws the whole bin as one quad list
X86_EXTERN_FUNC(__imp__sub_00045260);
X86_FUNC(sub_00045260) {
    if (blood::Hidden(ctx.ecx)) return ::kernel::Return(ctx, 0, 2);  // a blood bin while blood is off
    if (blood::Ours(ctx.ecx)) decals::Setup(ctx);  // the manager's states, which it skips with no bullet hole yet
    if (!decals::DrawBin(ctx, ctx.ecx, Read<uint32_t>(base, ctx.esp + 8))) return __imp__sub_00045260(ctx, base);
    ::kernel::Return(ctx, 0, 2);
}

// the decal limit (max_decals): the array's setup (0x45340, no arguments) and the next slot (0x44DF0, thiscall on the
// manager, no arguments) use an array of max_decals in place of the game's 512
X86_FUNC(sub_00045340) {
    decals::InitArray();
    ::kernel::Return(ctx, ctx.eax, 0);
}

X86_FUNC(sub_00044DF0) {
    uint32_t slot = decals::NextSlot(ctx, ctx.ecx);
    ::kernel::Return(ctx, slot, 0);
}

// Blood (src/common/blood.cpp, docs/blood.md): the soldier's bullet hit handler (virtual, thiscall on the soldier; the
// bullet, the collision)
X86_EXTERN_FUNC(__imp__sub_00069100);
X86_FUNC(sub_00069100) {
    blood::HitBegin(ctx, ctx.ecx, Read<uint32_t>(base, ctx.esp + 4), Read<uint32_t>(base, ctx.esp + 8));
    __imp__sub_00069100(ctx, base);
    blood::HitEnd(ctx);
}

// the shell's enemies killed statistic (thiscall; the count, a flag), added to only by the script built-in
// UpdatePlayerStats: the current script's soldier was killed (blood cloud on fatal head shots)
X86_EXTERN_FUNC(__imp__sub_00079870);
X86_FUNC(sub_00079870) {
    blood::Killed();
    __imp__sub_00079870(ctx, base);
}

// the decal manager's Init (once at startup, thiscall) and Reset (each level, thiscall): the blood splat bins join the
// game's bins, and their splats are cleared with the game's decals
X86_EXTERN_FUNC(__imp__sub_000453D0);
X86_FUNC(sub_000453D0) {
    __imp__sub_000453D0(ctx, base);
    decals::DrawEarly();
    blood::DecalsInit(ctx);
}

X86_EXTERN_FUNC(__imp__sub_00044DB0);
X86_FUNC(sub_00044DB0) {
    __imp__sub_00044DB0(ctx, base);
    decals::Resize();  // a changed max_decals (PC Options) from this level on
    decals::DrawEarly();
    blood::DecalsReset();
}

// the movie player (thiscall on 0x156268; path, flag): skip_intros skips the boot movies, a movie's frames are kept
// 4:3 while it plays (src/common/movies.h), and its subtitles show over it (src/common/movie_subtitles.h)
X86_EXTERN_FUNC(__imp__sub_000A7550);
X86_FUNC(sub_000A7550) {
    uint32_t path;
    std::memcpy(&path, base + ctx.esp + 4, 4);
    movies::Opening(base, path);
    moviesubs::Opened(base, path);
    movies::Started();
    __imp__sub_000A7550(ctx, base);
    movies::Ended();
    moviesubs::Closed();
}

// Loading the last game at launch (src/common/auto_load.h, docs/auto_load.md).
// a studio opens a screen (thiscall on the IStudio; 0, screen). The front end's setup (0x7DAE0, on the progress object
// 0x2FA430) makes the save manager, finds the devices and then opens the shell's first screen here: the first time,
// auto_load loads the game last used just before, so the main menu is set up from it (the next mission's pistol)
X86_EXTERN_FUNC(__imp__sub_000515C0);
X86_FUNC(sub_000515C0) {
    constexpr uint32_t kShellStudio = 0x2FA430 + 0x18F4;
    if (ctx.ecx == kShellStudio) {
        uint32_t regs[8] = {ctx.eax, ctx.ecx, ctx.edx, ctx.ebx, ctx.esp, ctx.ebp, ctx.esi, ctx.edi};
        autoload::FrontEndReady(ctx);
        ctx.eax = regs[0], ctx.ecx = regs[1], ctx.edx = regs[2], ctx.ebx = regs[3];
        ctx.esp = regs[4], ctx.ebp = regs[5], ctx.esi = regs[6], ctx.edi = regs[7];
    }
    __imp__sub_000515C0(ctx, base);
}

// the popup messages' draw (thiscall on the popup handler [0x17C298]): subtitle lines centred, their band fitted
X86_EXTERN_FUNC(__imp__sub_000842F0);
X86_FUNC(sub_000842F0) {
    uint32_t handler = ctx.ecx;
    subtitles::PopupsDrawing(ctx, handler);
    ctx.ecx = handler;
    __imp__sub_000842F0(ctx, base);
}

// the shell's message handler (the script's shell built-ins; message 65 sets the Subtitles option, shell +0x218 bit
// 0, from the game's Subtitles screen): a change there is taken into PC Options' Subtitles (src/common/subtitles.h)
X86_EXTERN_FUNC(__imp__sub_00050070);
X86_FUNC(sub_00050070) {
    uint32_t before = base[0x2FA648];
    __imp__sub_00050070(ctx, base);
    subtitles::ShellMessage(before);
}

// LoadGame (thiscall on 0x2FA430; device, index): the mission log's Load; a load that works is remembered
X86_EXTERN_FUNC(__imp__sub_0007DEE0);
X86_FUNC(sub_0007DEE0) {
    uint32_t device, index;
    std::memcpy(&device, base + ctx.esp + 4, 4);
    std::memcpy(&index, base + ctx.esp + 8, 4);
    __imp__sub_0007DEE0(ctx, base);
    autoload::Loaded(device, index, (ctx.eax & 0xFF) != 0);
}

// Bodies that stay (src/common/corpses.h, docs/corpses.md).
// a soldier's FadeOut (thiscall; the seconds), from the script built-in at its death: no fade while corpses is on
X86_EXTERN_FUNC(__imp__sub_00067CD0);
X86_FUNC(sub_00067CD0) {
    if (corpses::FadeOut(ctx.ecx)) return ::kernel::Return(ctx, 0, 1);
    __imp__sub_00067CD0(ctx, base);
}

// an animated object's MarkForDestruction (virtual, thiscall; the mode): queues its Destroy and takes it out of the
// scene; a dying soldier's body is drawn from the corpse list from now on
X86_EXTERN_FUNC(__imp__sub_00056200);
X86_FUNC(sub_00056200) {
    uint32_t node = ctx.ecx;
    bool dying = corpses::Dying(node);
    __imp__sub_00056200(ctx, base);
    if (dying) corpses::Marked(node);
}

// BSGO_Soldier::Destroy (virtual, thiscall on the script's game object): a corpse keeps its soldier object
X86_EXTERN_FUNC(__imp__sub_000316F0);
X86_FUNC(sub_000316F0) {
    if (corpses::Destroy(ctx, ctx.ecx)) return ::kernel::Return(ctx, 0, 0);
    __imp__sub_000316F0(ctx, base);
}

// the animated object pool's Init (thiscall; the object count; each level load) and its free list made again
// (thiscall, at the level's teardown): our extra room joins it
X86_EXTERN_FUNC(__imp__sub_00057F90);
X86_FUNC(sub_00057F90) {
    __imp__sub_00057F90(ctx, base);
    corpses::PoolReady();
}

X86_EXTERN_FUNC(__imp__sub_00057410);
X86_FUNC(sub_00057410) {
    __imp__sub_00057410(ctx, base);
    corpses::PoolReady();
}

// a soldier, player or player weapon taken from the pool (thiscall; id, class), a weapon from the weapon factory
// (thiscall; type, owner, index / crc, ...): neither checks for an empty pool, so the oldest body makes room
X86_EXTERN_FUNC(__imp__sub_00057A70);
X86_FUNC(sub_00057A70) {
    corpses::NeedObject(ctx);
    __imp__sub_00057A70(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_000999D0);
X86_FUNC(sub_000999D0) {
    corpses::NeedWeapon(ctx);
#if MOHF_DEV
    uint32_t caller = ::kernel::R32(ctx.esp);
#endif
    __imp__sub_000999D0(ctx, base);
#if MOHF_DEV
    dev::WeaponCreated(ctx.eax, caller);
#endif
}

X86_EXTERN_FUNC(__imp__sub_00099AF0);
X86_FUNC(sub_00099AF0) {
    corpses::NeedWeapon(ctx);
#if MOHF_DEV
    uint32_t caller = ::kernel::R32(ctx.esp);
#endif
    __imp__sub_00099AF0(ctx, base);
#if MOHF_DEV
    dev::WeaponCreated(ctx.eax, caller);
#endif
}

#if MOHF_DEV
// the weapon factory's DestroyWeapon (thiscall; the weapon), dev build only: the scene check watches the weapons bodies
// keep
X86_EXTERN_FUNC(__imp__sub_00099B60);
X86_FUNC(sub_00099B60) {
    dev::WeaponDestroyed(::kernel::R32(ctx.esp + 4), ::kernel::R32(ctx.esp));
    __imp__sub_00099B60(ctx, base);
}
#endif

// a skinning cache's init (thiscall; slots, vertices, bones), run by static initializers: bodies need more slots
X86_EXTERN_FUNC(__imp__sub_00036050);
X86_FUNC(sub_00036050) {
    if (corpses::SkinCacheInit(ctx)) return;
    __imp__sub_00036050(ctx, base);
}

// the level's teardown (after the level loop): the bodies go with the level
X86_EXTERN_FUNC(__imp__sub_00044A50);
X86_FUNC(sub_00044A50) {
    corpses::LevelEnd(ctx);
    __imp__sub_00044A50(ctx, base);
}
