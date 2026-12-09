// The head shot blood cloud (docs/blood.md, M11 step 7).
//
// Particle records. The particle system manager (0x1B4C40) has the level's records at +0x44 (0xF0 bytes each, the
// count at +0x48, the id at record +0x48; GC MOH_particle_Struct). The fields used: +0x71, +0x75, +0x7A colours
// (RGBA bytes), +0x79 the render type, +0x82/+0x84 emission rate and delay (shorts), +0x88 the system's life, +0x8C
// the seed, +0x90 position and +0x9C its range, +0xA8 velocity and +0xB4 its range, +0xC0 acceleration, +0xCC..+0xDC
// sizes, +0xE0 the particle's life, +0xE4/+0xE8 rotation and its rate, +0xEC the texture (shape file).
//
// Creating one. CParticleSystem::Create(id) (0x494B0 -> 0x483F0) finds the record by id in that table, takes an
// instanced system from the manager's pool (+0x58 the free list, linked through object +0x120; +0x54 the used list,
// +0x60 the count) and builds it by jumping to 0x480E0 (thiscall, the record). The system keeps the record (+0xF0) and
// reads it while it lives, so a copy of a record with other values makes a different effect; Create finds the copy
// when the table is pointed at it for the call. Its place is set with its virtual +0x84
// (SetLocalToWorld, a matrix: right +0, front +0x10, up +0x20, position +0x30), as the world's bullet hit handler does.
#include "blood.h"

#include <toml++/toml.hpp>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>
#include <string>

#include "app/app.h"
#include "core/log.h"
#include "core/snapshot.h"
#include "cpu/x86_context.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"

#if MOHF_DEV
#define DEV_LOG(...) LOGR(__VA_ARGS__)
#else
#define DEV_LOG(...) ((void)0)
#endif

namespace blood {
namespace {

constexpr uint32_t kManager = 0x1B4C40;
constexpr uint32_t kRecords = 0x44, kRecordCount = 0x48, kRecordBytes = 0xF0, kRecordId = 0x48;
constexpr uint32_t kCreate = 0x494B0;  // CParticleSystem::Create(id), cdecl
constexpr uint32_t kSetLocalToWorld = 0x84;

namespace fs = std::filesystem;

uint32_t g_record = 0;  // our copy (system region), rebuilt for each hit
CloudParams g_params;   // the defaults, or blood_cloud.toml
fs::file_time_type g_stamp{};

// blood_cloud.toml as written when missing: the defaults of CloudParams (blood.h), explained
const char* const kTemplate = R"(# Blood cloud: the red mist from head shots (needs blood on, PC Options > Display > Blood).
# Edit and save while the game runs: the next hit uses the new values. Delete this file to get the defaults back.
# Problems reading it are written to logs\mohf.log ("blood cloud:").
#
# The cloud is a copy of one of the game's particle effects with the changes below. The "scale" settings multiply
# the effect's own value (1.0 keeps it, 2.0 doubles it).

source = "6DA45FE8"   # the game particle effect to start from (hex id); 6DA45FE8 is the soldier's blood puff
all_hits = false      # true: a cloud on every bullet hit (handy while tuning); false: fatal head shots only
systems = 3           # copies of the effect started per hit (1-16): more is thicker
spread = 0.05         # how far apart those copies start, in metres, at random
axis = "bullet"       # which way the effect points: "bullet" (on along the bullet's path, out the far side),
                      # "normal" (out of the side that was hit, back toward the shooter) or "up"

# The game's values; -1 keeps the effect's own
emission_rate = -1    # particles given off each time (the blood puff: 1)
emission_delay = -1   # time between those emissions (the blood puff: 1); higher is sparser

# Scales
system_life = 1.0     # how long the effect keeps giving off particles (the blood puff: 0.1 s)
particle_life = 0.5   # how long each particle lasts (the blood puff: 1.44 s)
position_range = 1.0  # how far from the hit particles appear (0 in the blood puff: use [set] 0x9C.. for it)
velocity = 2.0        # the particles' base speed
velocity_range = 4.0  # the random part of their speed: how far the cloud spreads
acceleration = 1.0    # their drift or gravity (0 in the blood puff: use [set] 0xC0.. for it)
size = 1.0            # all the particle size values

colour = "610707"     # RRGGBB, replaces the effect's colour; "" keeps the effect's own (grey for the blood puff)
tint = "FFFFFF"       # RRGGBB, then multiplies the colour (can only darken: "800000" halves the red)
alpha = 1.0           # opacity scale: above 1 more solid, below 1 fainter

# [set]: write a number straight into the effect, after everything above (so it wins). One line per value:
#   "offset" = number
# The offset is where the value sits in the game's effect record, in hex. Numbers are the value itself, not a scale.
# Directions: x and y across the effect, z along its axis (see axis above). Times in seconds, distances in metres.
#   "0x88"  how long the effect gives off particles (system_life)
#   "0x90", "0x94", "0x98"  where particles start, x y z, from the hit
#   "0x9C", "0xA0", "0xA4"  random range of that start, x y z (scatters the particles)
#   "0xA8", "0xAC", "0xB0"  base speed, x y z
#   "0xB4", "0xB8", "0xBC"  random range of that speed, x y z
#   "0xC0", "0xC4", "0xC8"  acceleration, x y z (with axis = "up", a negative 0xC8 makes particles fall)
#   "0xCC", "0xD0", "0xD4", "0xD8", "0xDC"  the five size values (blood puff: 0.10 0.33 0.12 0.32 6.6; what each
#                                           one does exactly isn't known: try them one at a time)
#   "0xE0"  how long each particle lasts (particle_life)
#   "0xE4"  particle rotation, "0xE8" its rate of turn
# Example: a light scatter and particles sinking along the axis:
#   "0x9C" = 0.05
#   "0xA0" = 0.05
#   "0xC8" = -1.0
[set]
)";

uint32_t Hex(const toml::table& t, const char* key, uint32_t fallback) {
    if (auto s = t[key].value<std::string>()) {
        try {
            return uint32_t(std::stoul(*s, nullptr, 16));
        } catch (...) {
            LOGR("blood cloud: %s = \"%s\" isn't hex", key, s->c_str());
        }
    } else if (auto i = t[key].value<int64_t>()) {
        return uint32_t(*i);
    }
    return fallback;
}

void Read(const toml::table& t, CloudParams& p) {
    const CloudParams d;
    p = d;
    p.source = Hex(t, "source", d.source);
    p.all_hits = t["all_hits"].value_or(d.all_hits);
    p.systems = int(t["systems"].value_or(int64_t(d.systems)));
    p.spread = float(t["spread"].value_or(double(d.spread)));
    std::string axis = t["axis"].value_or(std::string("bullet"));
    p.axis = axis == "normal" ? 1 : axis == "up" ? 2 : 0;
    p.emission_rate = int(t["emission_rate"].value_or(int64_t(d.emission_rate)));
    p.emission_delay = int(t["emission_delay"].value_or(int64_t(d.emission_delay)));
    p.system_life = float(t["system_life"].value_or(double(d.system_life)));
    p.particle_life = float(t["particle_life"].value_or(double(d.particle_life)));
    p.position_range = float(t["position_range"].value_or(double(d.position_range)));
    p.velocity = float(t["velocity"].value_or(double(d.velocity)));
    p.velocity_range = float(t["velocity_range"].value_or(double(d.velocity_range)));
    p.acceleration = float(t["acceleration"].value_or(double(d.acceleration)));
    p.size = float(t["size"].value_or(double(d.size)));
    if (auto c = t["colour"].value<std::string>()) p.colour = c->empty() ? -1 : int64_t(Hex(t, "colour", 0));
    p.tint = Hex(t, "tint", d.tint);
    p.alpha = float(t["alpha"].value_or(double(d.alpha)));
    if (const toml::table* set = t["set"].as_table())
        for (auto&& [k, v] : *set) {
            if (p.set_count >= CloudParams::kSetMax) break;
            try {
                p.set_at[p.set_count] = uint32_t(std::stoul(std::string(k.str()), nullptr, 0));
                p.set_value[p.set_count] = float(v.value_or(0.0));
                p.set_count++;
            } catch (...) {
                LOGR("blood cloud: [set] key \"%s\" isn't an offset", std::string(k.str()).c_str());
            }
        }
}
uint32_t g_matrix = 0;
std::mt19937 g_rng{std::random_device{}()};

float Rand(float lo, float hi) { return std::uniform_real_distribution<float>(lo, hi)(g_rng); }

struct V3 {
    float x = 0, y = 0, z = 0;
};
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 Cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 Norm(V3 a) {
    float l = std::sqrt(Dot(a, a));
    return l > 1e-6f ? a * (1.0f / l) : V3{};
}

float F(uint32_t va) {
    float v;
    std::memcpy(&v, ::kernel::HostPtr(va), 4);
    return v;
}
void WF(uint32_t va, float v) { std::memcpy(::kernel::HostPtr(va), &v, 4); }
uint8_t* B(uint32_t va) { return static_cast<uint8_t*>(::kernel::HostPtr(va)); }
[[maybe_unused]] int16_t S16(uint32_t va) {
    int16_t v;
    std::memcpy(&v, ::kernel::HostPtr(va), 2);
    return v;
}
void WS16(uint32_t va, int v) {
    int16_t s = int16_t(std::clamp(v, -32768, 32767));
    std::memcpy(::kernel::HostPtr(va), &s, 2);
}

uint32_t FindRecord(uint32_t id) {
    uint32_t base = ::kernel::R32(kManager + kRecords), n = ::kernel::R32(kManager + kRecordCount);
    if (!base || n > 4096) return 0;
    for (uint32_t i = 0; i < n; i++)
        if (::kernel::R32(base + i * kRecordBytes + kRecordId) == id) return base + i * kRecordBytes;
    return 0;
}

#if MOHF_DEV
uint32_t g_dumped = 0;  // the source record last listed (dev log)

void Dump(const char* what, uint32_t r) {
    auto c = [&](uint32_t o) { return ::kernel::R32(r + o); };
    DEV_LOG("blood cloud: %s %08X: render %u, colours %08X %08X %08X (bytes RGBA, read LE), fog flags %02X, "
            "emission %d delay %d, texture %08X",
            what, c(kRecordId), *B(r + 0x79), c(0x71), c(0x75), c(0x7A), *B(r + 0x70), S16(r + 0x82), S16(r + 0x84),
            c(0xEC));
    DEV_LOG("blood cloud:   life %.3f (particle %.3f), seed %d, position %.3f %.3f %.3f +- %.3f %.3f %.3f",
            F(r + 0x88), F(r + 0xE0), int32_t(c(0x8C)), F(r + 0x90), F(r + 0x94), F(r + 0x98), F(r + 0x9C), F(r + 0xA0),
            F(r + 0xA4));
    DEV_LOG("blood cloud:   velocity %.3f %.3f %.3f +- %.3f %.3f %.3f, acceleration %.3f %.3f %.3f", F(r + 0xA8),
            F(r + 0xAC), F(r + 0xB0), F(r + 0xB4), F(r + 0xB8), F(r + 0xBC), F(r + 0xC0), F(r + 0xC4), F(r + 0xC8));
    DEV_LOG("blood cloud:   size %.3f %.3f %.3f %.3f %.3f, rotation %.3f rate %.3f", F(r + 0xCC), F(r + 0xD0),
            F(r + 0xD4), F(r + 0xD8), F(r + 0xDC), F(r + 0xE4), F(r + 0xE8));
}

// every record of the level, once a level (dev log): to pick another source
void List() {
    static uint32_t listed = 0;
    uint32_t base = ::kernel::R32(kManager + kRecords), n = ::kernel::R32(kManager + kRecordCount);
    if (base == listed || !base || n > 4096) return;
    listed = base;
    DEV_LOG("blood cloud: %u particle records", n);
    for (uint32_t i = 0; i < n; i++) {
        uint32_t r = base + i * kRecordBytes;
        DEV_LOG("blood cloud:   %08X render %u colour %08X emission %d life %.2f/%.2f size %.3f %.3f vel %.2f %.2f %.2f "
                "texture %08X",
                ::kernel::R32(r + kRecordId), *B(r + 0x79), ::kernel::R32(r + 0x71), S16(r + 0x82), F(r + 0x88),
                F(r + 0xE0), F(r + 0xCC), F(r + 0xD0), F(r + 0xA8), F(r + 0xAC), F(r + 0xB0), ::kernel::R32(r + 0xEC));
    }
}

#endif

void Build(const CloudParams& p, uint32_t src) {
    std::memcpy(::kernel::HostPtr(g_record), ::kernel::HostPtr(src), kRecordBytes);
    uint32_t r = g_record;
    if (p.emission_rate >= 0) WS16(r + 0x82, p.emission_rate);
    if (p.emission_delay >= 0) WS16(r + 0x84, p.emission_delay);
    WF(r + 0x88, F(r + 0x88) * p.system_life);
    WF(r + 0xE0, F(r + 0xE0) * p.particle_life);
    for (int k = 0; k < 3; k++) {
        WF(r + 0x9C + 4 * k, F(r + 0x9C + 4 * k) * p.position_range);
        WF(r + 0xA8 + 4 * k, F(r + 0xA8 + 4 * k) * p.velocity);
        WF(r + 0xB4 + 4 * k, F(r + 0xB4 + 4 * k) * p.velocity_range);
        WF(r + 0xC0 + 4 * k, F(r + 0xC0 + 4 * k) * p.acceleration);
    }
    for (uint32_t o = 0xCC; o <= 0xDC; o += 4) WF(r + o, F(r + o) * p.size);
    const uint32_t tint[3] = {(p.tint >> 16) & 0xFF, (p.tint >> 8) & 0xFF, p.tint & 0xFF};
    for (uint32_t c : {0x71u, 0x75u, 0x7Au}) {
        uint8_t* px = B(r + c);
        if (p.colour >= 0)
            for (int k = 0; k < 3; k++) px[k] = uint8_t(p.colour >> (16 - 8 * k));
        for (int k = 0; k < 3; k++) px[k] = uint8_t(px[k] * tint[k] / 255);
        px[3] = uint8_t(std::clamp(px[3] * p.alpha + 0.5f, 0.0f, 255.0f));
    }
    for (int i = 0; i < p.set_count && i < CloudParams::kSetMax; i++)
        if (p.set_at[i] + 4 <= kRecordBytes) WF(r + p.set_at[i], p.set_value[i]);
}

// an instanced system from our record: the game's Create(id) with the manager's record table pointed at our record
// alone for the call (its constructor 0x480E0 is reached only by Create's jump, so it can't be called itself)
uint32_t Create(X86Context& ctx) {
    uint32_t base = ::kernel::R32(kManager + kRecords), count = ::kernel::R32(kManager + kRecordCount);
    ::kernel::W32(kManager + kRecords, g_record);
    ::kernel::W32(kManager + kRecordCount, 1);
    uint32_t sys = ::kernel::CallGuest(ctx, kCreate, {::kernel::R32(g_record + kRecordId)});
    ::kernel::W32(kManager + kRecords, base);
    ::kernel::W32(kManager + kRecordCount, count);
    return sys;
}

void Place(X86Context& ctx, uint32_t sys, V3 pos, V3 up) {
    // as the world's hit handler builds its matrix: front from up and x, right from front and up
    V3 front, right;
    if (std::fabs(up.x) <= 0.9999f) {
        front = Norm(Cross(up, V3{1, 0, 0}));
        right = Cross(front, up);
    } else {
        right = Norm(Cross(up, V3{0, 0, 1}));
        front = Cross(up, right);
    }
    const V3 rows[4] = {right, front, up, pos};
    for (int i = 0; i < 4; i++) {
        WF(g_matrix + i * 16, rows[i].x);
        WF(g_matrix + i * 16 + 4, rows[i].y);
        WF(g_matrix + i * 16 + 8, rows[i].z);
        WF(g_matrix + i * 16 + 12, i == 3 ? 1.0f : 0.0f);
    }
    uint32_t ecx = ctx.ecx;
    ctx.ecx = sys;
    ::kernel::CallGuest(ctx, ::kernel::R32(::kernel::R32(sys) + kSetLocalToWorld), {g_matrix});
    ctx.ecx = ecx;
}

}  // namespace

void CloudFile() {
    fs::path path = app::ExeDir() / "blood_cloud.toml";
    std::error_code ec;
    if (!fs::exists(path, ec)) {
        std::ofstream(path) << kTemplate;
        LOGR("blood cloud: wrote %s with the defaults", path.string().c_str());
    }
    auto stamp = fs::last_write_time(path, ec);
    if (ec || stamp == g_stamp) return;
    g_stamp = stamp;
    try {
        Read(toml::parse_file(path.string()), g_params);
        const CloudParams& p = g_params;
        LOGR("blood cloud: read %s: source %08X, %s, %d systems, spread %.2f, axis %d, emission %d/%d, life x%.2f/x%.2f, "
             "position range x%.2f, velocity x%.2f +-x%.2f, acceleration x%.2f, size x%.2f, colour %06llX, tint %06X, "
             "alpha x%.2f, %d raw",
             path.filename().string().c_str(), p.source, p.all_hits ? "all hits" : "head hits", p.systems, p.spread,
             p.axis, p.emission_rate, p.emission_delay, p.system_life, p.particle_life, p.position_range, p.velocity,
             p.velocity_range, p.acceleration, p.size, (long long)(p.colour & 0xFFFFFF), p.tint, p.alpha, p.set_count);
    } catch (const toml::parse_error& e) {
        LOGR("blood cloud: %s: %s (line %u); keeping the last values", path.filename().string().c_str(),
             std::string(e.description()).c_str(), unsigned(e.source().begin.line));
    }
}

bool CloudAllHits() {
    CloudFile();
    return g_params.all_hits;
}

void Cloud(X86Context& ctx, const float point[3], const float normal[3], const float dir[3]) {
    CloudFile();
#if MOHF_DEV
    List();
#endif
    const CloudParams& p = g_params;
    if (!g_record) g_record = mem::AllocSystem(kRecordBytes, 16);
    if (!g_matrix) g_matrix = mem::AllocSystem(0x40, 16);
    if (!g_record || !g_matrix) return;
    uint32_t src = FindRecord(p.source);
    if (!src) {
        static uint32_t told = 0;
        if (told != p.source) LOGR("blood: no particle record %08X in this level; no blood cloud", p.source);
        told = p.source;
        return;
    }
#if MOHF_DEV
    if (src != g_dumped) {
        Dump("source", src);
        g_dumped = src;
    }
#endif
    Build(p, src);
    V3 at{point[0], point[1], point[2]};
    V3 up = p.axis == 1 ? Norm(V3{normal[0], normal[1], normal[2]})
          : p.axis == 2 ? V3{0, 0, 1}
                        : Norm(V3{dir[0], dir[1], dir[2]});
    if (Dot(up, up) < 0.5f) up = V3{0, 0, 1};
    int made = 0;
    for (int i = 0; i < std::clamp(p.systems, 1, 16); i++) {
        uint32_t sys = Create(ctx);
        if (!sys) break;
        V3 j{Rand(-1, 1), Rand(-1, 1), Rand(-1, 1)};
        Place(ctx, sys, at + j * p.spread, up);
        made++;
    }
    DEV_LOG("blood cloud: %d of %d systems at %.2f %.2f %.2f", made, p.systems, at.x, at.y, at.z);
}

void SaveCloudState(snapshot::Writer& w) {
    w.Pod(g_record);
    w.Pod(g_matrix);
}

void RestoreCloudState(snapshot::Reader& r) {
    r.Pod(g_record);
    r.Pod(g_matrix);
}

}  // namespace blood
