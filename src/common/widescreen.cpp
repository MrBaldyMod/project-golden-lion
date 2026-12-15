// Widescreen (widescreen.h, docs/widescreen.md): the renderer extension that squeezes the 2D of a widened frame and
// picks the shape each frame is shown at. The 3D view is widened in src/game/hooks.cpp (the camera setter 0x42790 and
// the weapon model's projection 0x53A80).
#include "widescreen.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>

#include "app/app.h"
#include "core/log.h"
#include "gpu/ext.h"
#include "kernel/kernel.h"
#include "lighting.h"
#include "movies.h"
#include "smaa.h"

namespace widescreen {

bool g_enabled = true;
bool g_hud_edges = true;

namespace {

constexpr float kNarrow = 4.0f / 3.0f, kWide = 16.0f / 9.0f;
constexpr uint32_t kZAlways = 0x207;            // NV2A depth function
constexpr uint32_t kPaused = 0x2FA370 + 0x6C;   // byte: the game is paused (0x70B70)
constexpr int64_t kPlayMs = 500;                // a player's camera set this recently: in play
constexpr float kLeftMargin = 0.1f;             // of the width: the HUD's left margin (typed text at x 40)

std::atomic<int64_t> g_camera_ms{-1000000};
std::atomic<float> g_shown{kNarrow};  // the shape the last frame was shown at
std::atomic<bool> g_stretched{false};  // ... with its 4:3 picture stretched to it whole (menus, loading screens)

int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

bool Enabled() { return std::atomic_ref<bool>(g_enabled).load(std::memory_order_relaxed); }

// where a pretransformed draw's vertices are across a w pixel wide frame (v0.x, v0.y)
struct Span {
    float lo = 1e30f, hi = -1e30f;  // x range
    // a straight side on the frame's left or right edge: two vertices there at different heights, as a bar or a
    // full-screen piece has (a rotating quad pokes one corner past the edge)
    bool left = false, right = false;
};

// false when its positions are not plain floats
bool DrawX(const gpu::Assembled& a, float w, Span& out) {
    if (!(a.regs & 1) || (a.decode & 0xF)) return false;
    const gpu::VertexElement& e = a.elements[0];
    if (e.buffer >= a.buffer_count) return false;
    bool floats = e.format == DXGI_FORMAT_R32G32B32A32_FLOAT || e.format == DXGI_FORMAT_R32G32B32_FLOAT ||
                  e.format == DXGI_FORMAT_R32G32_FLOAT;
    const gpu::VertexBuffer& b = a.buffers[e.buffer];
    if (!floats || !b.src || !b.stride) return false;
    Span s;
    float left_y = NAN, right_y = NAN;
    for (uint32_t i = 0; i < a.vertex_count; i++) {
        size_t at = size_t(i) * b.stride + e.offset;
        if (at + 8 > b.bytes) break;
        float p[2];
        std::memcpy(p, b.src + at, 8);
        if (!std::isfinite(p[0]) || !std::isfinite(p[1])) return false;
        s.lo = std::min(s.lo, p[0]);
        s.hi = std::max(s.hi, p[0]);
        auto side = [&](bool on, float& y, bool& found) {
            if (!on || found) return;
            if (std::isnan(y)) y = p[1];
            else if (std::fabs(p[1] - y) > 1.0f) found = true;
        };
        side(p[0] <= 0.5f, left_y, s.left);
        side(p[0] >= w - 1.5f, right_y, s.right);
    }
    out = s;
    return s.lo <= s.hi;
}

class Squeeze : public gpu::Extension {
public:
    bool Edits() const override { return false; }

    bool Bound(gpu::Context& c, const gpu::State& s, gpu::Target* rt, gpu::Target* ds, bool pretransformed) override {
        c.GuestSize(frame_w_, frame_h_);
        bool again = lighting::Bound(c, s, rt, ds, pretransformed);
        // after the lighting, which runs at the same 2D draw in a cutscene
        if (smaa::Bound(c, s, rt, ds, pretransformed)) again = true;
        return again;
    }

    void Clearing(gpu::Context& c, const gpu::State& s, uint32_t flags) override {
        lighting::Clearing(c, s, flags);
        smaa::Clearing(c, s, flags);
    }

    void Jitter(const gpu::State&, bool pretransformed, const gpu::Target* rt, float* jitter) override {
        smaa::Jitter(pretransformed, rt, jitter);
    }

    void Reset(gpu::Context& c) override {
        lighting::Reset(c);
        smaa::Reset(c);
    }

    void BeginDraw(const gpu::State&) override { masked_ = false; }

    // a texture with an opaque black border: a full screen mask (a scope's), whose corners are on the screen's
    // edges; drawn in texture mode its middle keeps its shape and the border fills the sides
    void Decoded(const gpu::TextureDesc& d, const gpu::FormatInfo& f, uint32_t face, uint32_t level,
                 const std::vector<uint8_t>& px, uint32_t pitch, uint8_t& flags) override {
        if (face || level || f.host != gpu::Host::BGRA8 || d.width < 16 || d.height < 16) return;
        auto black = [&](uint32_t x, uint32_t y) {
            const uint8_t* t = px.data() + size_t(y) * pitch + size_t(x) * 4;
            return t[0] < 8 && t[1] < 8 && t[2] < 8 && t[3] > 247;
        };
        for (uint32_t x = 0; x < d.width; x++)
            if (!black(x, 0) || !black(x, d.height - 1)) return;
        for (uint32_t y = 0; y < d.height; y++)
            if (!black(0, y) || !black(d.width - 1, y)) return;
        flags |= kMaskTexture;
    }

    void Sampled(const gpu::TextureDesc&, const gpu::Target*, uint8_t flags, gpu::TexInfo&) override {
        masked_ = masked_ || (flags & kMaskTexture);
    }

    void ScreenX(const gpu::State& s, const gpu::Assembled& a, const float (*)[4], const gpu::Target* rt,
                 float* screen) override {
        draws_++;
        if (!active_ || !rt || rt->gw != frame_w_ || rt->gh != frame_h_) return;
        bool depth = s.rs[gpu::kRsZEnable] && s.simple[gpu::kMZFunc >> 2] != kZAlways;
        if (!a.pretransformed) {
            // the 3D world (the sky box, drawn first, has no depth test): this frame is shown wide
            if (depth && !world_) world_ = in_play_;
            return;
        }
        // the HUD, text and the pause screen are drawn after the world, in console pixels, with no depth test
        if (!world_ || depth) return;
        screen[0] = 1.0f / widen_;
        screen[1] = float(rt->gw) / 2;
        screen[2] = masked_ ? 1.0f : 0.0f;
        // the side edges are kept only for a draw across the whole frame (a fade, a full-screen mask); one reaching
        // past a single edge, as the compass's rotating quad does at the left, is squeezed whole, or that corner
        // would stay put and stretch it
        // the side edges are kept for a draw with a straight side on the frame's edge (a fade, the scope's black bars
        // and mask), whose vertices there stay while the rest are squeezed, so it still reaches the edge. Any other
        // draw is squeezed whole: the compass's rotating quad pokes one corner past the left edge at some angles,
        // and that corner kept would stretch it.
        float w = float(rt->gw), mid = w / 2;
        Span sp;
        bool known = DrawX(a, w, sp);
        if (!known || sp.left || sp.right) return;
        screen[3] = 1.0f;
        // HUD at the edges (not while paused, whose menu text would split): a draw wholly left of the middle (the
        // compass) is squeezed toward the left edge instead, one wholly right of it (the ammo) toward the right, so
        // each half of the 4:3 HUD sits against its side of the frame, margins included; a draw across the middle
        // (the crosshair, centred messages) stays in the middle
        // (the crosshair, centred messages) stays in the middle. Text from the left margin that runs past the middle
        // (the typed mission place and time above the compass, x 40) stays with the left half: one starting within
        // the margin and centred well left of the middle
        if (edges_ && sp.hi < mid) screen[1] = 0.0f;
        else if (edges_ && sp.lo > mid) screen[1] = w;
        else if (edges_ && sp.lo < w * kLeftMargin && sp.lo + sp.hi < mid * 1.8f) screen[1] = 0.0f;
    }

    // in play every frame is drawn anew: a draw may wait a frame or two for a shader made in the background
    bool DeferShaders() override { return InPlay(); }

    float PresentAspect(float aspect) override {
        // a present with no draws since the last (the same frame shown again) keeps its shape
        if (draws_) {
            lighting::FrameDone();
            smaa::FrameDone();
            shown_wide_ = world_;
            stretch_ = false;
            draws_ = 0;
            world_ = false;
            // read once a frame: the setting, the output's shape (a monitor lookup) and the game's state
            bool active = Enabled() && aspect > kNarrow * 1.01f;
            active_ = active;
            widen_ = active ? aspect / kNarrow : 1.0f;
            in_play_ = active && InPlay();
            edges_ = in_play_ && std::atomic_ref<bool>(g_hud_edges).load(std::memory_order_relaxed) &&
                     !kernel::G<uint8_t>(kPaused);
            if (!active) shown_wide_ = false;
            // out of play the menus and loading screens fill the wide frame, their 4:3 picture stretched (until
            // they have art of their own); movies keep the 4:3 shape
            stretch_ = active && !shown_wide_ && !in_play_ && !movies::Playing();
            g_stretched.store(stretch_, std::memory_order_relaxed);
        }
        float shown = shown_wide_ || stretch_ ? aspect : kNarrow;
        if (shown != g_shown.load(std::memory_order_relaxed)) {
            g_shown.store(shown, std::memory_order_relaxed);
            LOGR("widescreen: frames shown at %.3f%s", shown, stretch_ ? " (stretched)" : "");
        }
        return shown;
    }

private:
    static constexpr uint8_t kMaskTexture = 1;  // the extension's bit of the texture flags
    bool masked_ = false;      // the draw samples a kMaskTexture
    bool active_ = false;      // widescreen on and a wide output, as of the last present
    bool in_play_ = false;     // ... and the game in play
    bool edges_ = false;       // ... not paused, and the HUD placed at the frame's edges (g_hud_edges)
    float widen_ = 1.0f;
    bool world_ = false;       // this frame drew the 3D world in play: shown wide, its 2D squeezed
    bool shown_wide_ = false;  // the last frame's world_
    bool stretch_ = false;     // the last frame is out of play and not a movie: stretched to the wide frame
    uint64_t draws_ = 0;       // since the last present
    uint32_t frame_w_ = 0, frame_h_ = 0;
};

}  // namespace

// in play: the game sets a player's camera each frame, and while paused it still draws the world behind the pause
// screen. Not in the front end, whose 3D (if any) has cameras of its own that are not widened.
bool InPlay() { return NowMs() - g_camera_ms.load(std::memory_order_relaxed) < kPlayMs || kernel::G<uint8_t>(kPaused); }

void Start() {
    gpu::SetExtension(std::make_unique<Squeeze>());
    LOGI("widescreen: %s", g_enabled ? "on" : "off");
}

float Widen() { return Enabled() && app::Widescreen() ? kWide / kNarrow : 1.0f; }

void CameraSet() { g_camera_ms.store(NowMs(), std::memory_order_relaxed); }

Rect Picture(float w, float h) {
    // the shown frame fitted into the window as BlitFrame does, then its middle 4:3: the whole frame when shown 4:3
    // or stretched, the part the 2D is squeezed into when shown wide
    float aspect = g_shown.load(std::memory_order_relaxed);
    float fw = std::min(w, h * aspect), fh = fw / aspect;
    if (g_stretched.load(std::memory_order_relaxed)) return {(w - fw) / 2, (h - fh) / 2, fw, fh};
    float pw = fh * kNarrow;
    return {(w - pw) / 2, (h - fh) / 2, pw, fh};
}

}  // namespace widescreen
