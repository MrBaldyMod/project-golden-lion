#pragma once
// Lighting (docs/lighting.md, docs/PLAN.md M12). Our own lighting on top of the game's baked look, as passes the
// renderer extension runs between draws. In play, each frame's view x projection is taken from the world's draws and
// the world's depth is read before the first-person weapon, so a pass can rebuild every pixel's world position.
// Atmosphere (step 2): god rays toward the level's sun and distance fog, tuned per level in resources\lighting.toml.
// Dynamic lights (step 3): the game's own lights (explosions, muzzle flashes, fires) light the world's pixels too.
// Lamps: lights of our own at chosen spots, per level (placed with the dev editor), drawn with the dynamic lights.
// Volumetric fog: height fog in the air (thicker low down), and the lights glowing in it (half size).
// Contact shadows: each lit pixel looks along the depth toward its light; something on screen in the way shadows it.
// Ambient occlusion (step 3): corners and creases darkened, from the depth (half size, blurred in the composite).
// The check views (dev build, F4) show the rebuilt positions; the dev editor (F2) tunes a level live.
#include <cstdint>
#include <string>
#include <vector>

struct X86Context;

namespace gpu {
class Context;
struct State;
struct Target;
}  // namespace gpu

namespace lighting {

extern bool g_atmosphere;  // atmosphere in settings.toml: god rays and fog where the level has them (default off)
extern bool g_lights;      // dynamic_lights in settings.toml: the game's lights light the world (default off)
extern bool g_ssao;        // ssao in settings.toml: ambient occlusion on the world (default off)
extern bool g_vfog;        // volumetric_fog in settings.toml: height fog, and the lights glow in it (default off)
extern bool g_shadows;     // contact_shadows in settings.toml: things on screen block the dynamic lights (default off)
extern bool g_editing;     // the dev editor is open: atmosphere and lights drawn whatever the settings

// the check view: 0 off, else one of these drawn over the world before the weapon
enum CheckView : int { kOff = 0, kGrid, kNormals, kDepth, kOcclusion, kCheckViews };
extern int g_check_view;  // any thread; the render thread reads it once a frame
const char* CheckViewName(int view);

// a lamp: a light of our own that stays where it was put (world units, z up)
struct Lamp {
    float place[3] = {0, 0, 0};
    uint32_t colour = 0xFFD8A0;  // RRGGBB
    float radius = 6;            // units it reaches
    float strength = 1;          // times the colour
    float flicker = 0;           // 0 steady (electric), 1 a flame's flicker
};

// a level's atmosphere. World z is up; yaw from +x toward +y, pitch above the horizon.
struct Params {
    float sun_yaw = 45, sun_pitch = 35;  // degrees: where the sun is
    uint32_t sun_colour = 0xFFE2B0;      // RRGGBB, the rays' colour
    float rays = 0;                      // god ray strength, 0 none
    float rays_length = 0.85f;           // how far toward the sun each pixel looks, of the way there
    float rays_decay = 0.96f;            // each step's weight of the last
    float rays_threshold = 0.55f;        // sky brightness (0..1) that shines
    float rays_reach = 120;              // degrees from the sun where the rays are gone (180: always shown)
    float rays_air = 25;                 // units of air in front of a surface for ~63% of the rays on it
    float sun_glow = 0;                  // a bright disc at the sun added to what shines (for skies with no sun)
    float sun_size = 0.08f;              // its radius, of the screen height
    float fog = 0;                       // fog density, per 100 units past fog_start; 0 none
    float fog_start = 10;                // units from the eye
    uint32_t fog_colour = 0x8C96A0;      // RRGGBB
    float lights = 1;                    // dynamic light strength, 0 none
    float lights_range = 1;              // times each light's own radius
    float ao = 1;                        // ambient occlusion strength, 0 none
    float ao_radius = 1;                 // units around a point that shade it
    float ao_distance = 100;             // units from the eye where it has faded out (from half that), 0 no limit
    float shadows = 1;                   // contact shadow strength, 0 none (1: a blocked light is gone)
    float shadows_length = 3;            // units from each pixel toward its light that are looked along
    float vfog = 0;                      // volumetric (height) fog density a unit at its base, 0 none
    float vfog_height = 0;               // world z of its base: thicker below, thinner above
    float vfog_falloff = 0.2f;           // how fast it thins above the base, a unit of height
    uint32_t vfog_colour = 0x8C96A0;     // RRGGBB
    float vfog_glow = 1;                 // how bright the dynamic lights and lamps glow in it
    float vfog_forward = 0.4f;           // more glow looking toward a light (0 the same all round)
    float vfog_water = -100000;          // the water's height: no fog under it (the default: no water)
    std::vector<Lamp> lamps;             // drawn with the dynamic lights
};

// the current level as "mission_level" ("1_1", the data\1\1_1 folder), "" when not known; any thread
std::string Level();
// the level's atmosphere: the editor's live values while it has any, else lighting.toml's (its [default] under the
// level's own table)
Params LevelParams();
// dev editor: values drawn at once for the current level (nullptr drops them); the file is untouched
void SetLive(const Params* p);
// dev editor: writes p as the current level's table in lighting.toml; false when it could not
bool SaveLevel(const Params& p);
// the last frame's view direction, in the Params angles; false before any frame in play
bool ViewAngles(float& yaw, float& pitch);

// game thread, after each gameplay frame (hooks.cpp, 0xA8230): the game's live lights taken for the next frame drawn
void GameFrame(X86Context& ctx);
// game thread: a weapon has just fired (FireBullet, gunfire.cpp's 0x991D6 hook): a muzzle flash light at the next GameFrame
void Shot(uint32_t weapon);

// render thread, from the extension (widescreen.cpp): each draw's targets are bound; true binds them again
bool Bound(gpu::Context& c, const gpu::State& s, gpu::Target* rt, gpu::Target* ds, bool pretransformed);
// render thread, from the extension: a clear (D3DCLEAR flags) is about to run
void Clearing(gpu::Context& c, const gpu::State& s, uint32_t flags);
// render thread, from the extension: the targets were dropped (our own textures go too)
void Reset(gpu::Context& c);
// render thread: a frame with draws was presented
void FrameDone();
// render thread: the frame's view x projection so far (row vectors, clip = m * world) and the rows that take a
// pixel's ndc and stored depth back to the world (as the passes use them); false when not known yet. Tracked in play
// while lighting draws or smaa::TracksView asks for it
bool FrameView(float m[16], float rows[16]);

// dev editor: the lamp to show pulsing (index in the live values' lamps), -1 none
extern int g_lamp_selected;
// dev editor: asks the game thread for the world point under the crosshair (taken at the next GameFrame)
void RequestAim();
// dev editor: that point, lifted a little off the surface toward the eye, once it is known; false until then.
// hit is false when nothing was met within 100 units (the point is then 3 units ahead).
bool TakeAim(float place[3], bool& hit);
// the main camera's place and forward; any thread
void Eye(float place[3], float forward[3]);

// the last frame's numbers, for the dev overlay
struct Stats {
    uint32_t world_draws;  // world draws by a vertex program, whose c0..c3 were looked at
    uint32_t matched;      // of those, how many had the chosen view x projection
    uint32_t passes;       // passes run
    bool ran;              // the frame's pass ran (in play, world depth found)
    uint32_t lights;       // the game's lights drawn
    uint32_t culled;       // lights left out as outside the view
};
Stats LastStats();

}  // namespace lighting
