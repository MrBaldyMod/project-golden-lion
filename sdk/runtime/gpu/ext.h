#pragma once
// A game's additions to the D3D12 renderer: hooks at fixed points of the console path, none of which run without one
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "gpu/shaders.h"
#include "gpu/state.h"
#include "gpu/target.h"
#include "gpu/texture.h"
#include "gpu/vertex.h"

namespace gpu {

// a console surface the Direct3D 12 renderer draws into
struct Target : TargetBase {
    Microsoft::WRL::ComPtr<ID3D12Resource> res;
    uint32_t view = 0;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    Microsoft::WRL::ComPtr<ID3D12Resource> fb;  // copy read by draws that sample the target they render to
    D3D12_RESOURCE_STATES fb_state = D3D12_RESOURCE_STATE_COPY_DEST;
};

// what the renderer lends an extension, on the render thread
class Context {
public:
    virtual ID3D12Device* Device() = 0;
    virtual ID3D12GraphicsCommandList* List() = 0;
    virtual void Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES want) = 0;
    virtual void Release(Microsoft::WRL::ComPtr<ID3D12Resource> r) = 0;  // once the GPU is past this frame
    virtual D3D12_CPU_DESCRIPTOR_HANDLE View(const Target& t) = 0;       // a colour target's RTV
    virtual void Unbind() = 0;                                           // the next draw binds its targets again
    virtual ID3D12Resource* Feedback(Target& t) = 0;                     // a copy of t to read while drawing to it
    // src over the bound viewport; taps per axis, colour times mul
    virtual void Blit(ID3D12Resource* src, DXGI_FORMAT fmt, const float uvrect[4], bool gamma, bool alpha, uint32_t taps, float mul,
                      DXGI_FORMAT rtv) = 0;
    // a full screen pass: hlsl holds vs and entry, src is t0 to t3, p is b1 (floats of it, at most 1024), blend >= 0
    // blends by that factor
    virtual void Pass(const char* hlsl, const char* entry, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE rh, uint32_t w, uint32_t h,
                      ID3D12Resource* const src[4], const DXGI_FORMAT fmt[4], const float* p, float blend,
                      uint32_t floats = 8) = 0;
    virtual void Capture(Target& t, const char* tag, float mul) = 0;  // F3: saves t as NNNN_tag_data
    virtual float Scale() const = 0;                                  // render scale
    virtual void GuestSize(uint32_t& w, uint32_t& h) const = 0;       // the title's back buffer
    virtual uint64_t Presents() const = 0;
};

class Extension {
public:
    virtual ~Extension() = default;
    virtual const ShaderHooks* Shaders() const { return nullptr; }
    // settings at init and each present; true remakes every target
    virtual bool Settings() { return false; }
    // after Init, and after the targets were dropped for a remake
    virtual void Reset(Context&) {}
    // a surface looked up as a target: false leaves it unbound, key picks another copy of it
    virtual bool TargetKey(const Surface&, bool /*depth*/, uint64_t& /*key*/) { return true; }
    // a new target: scale from the render scale, fmt of a colour target
    virtual void MakeTarget(const Surface&, bool /*depth*/, uint32_t /*gw*/, uint32_t /*gh*/, float& /*scale*/, DXGI_FORMAT& /*fmt*/) {}
    virtual void BeginDraw(const State&) {}
    virtual void EndDraw() {}
    // targets bound for a draw; true binds them again
    virtual bool Bound(Context&, const State&, Target* /*rt*/, Target* /*ds*/, bool /*pretransformed*/) { return false; }
    // a clear (D3DCLEAR flags) of the state's targets is about to run; the targets the last draw bound are still
    // there to read
    virtual void Clearing(Context&, const State&, uint32_t /*flags*/) {}
    // stage samples surface data: key picks the copy, k its texels per render scale texel, box allows the spread taps
    virtual void Sample(uint32_t /*data*/, bool /*depth*/, int /*stage*/, uint64_t& /*key*/, float& /*k*/, bool& /*box*/) {}
    // bound: the target, or a texture with the flags Decoded gave it
    virtual void Sampled(const TextureDesc&, const Target*, uint8_t /*flags*/, TexInfo&) {}
    // a texture level decoded for upload
    virtual void Decoded(const TextureDesc&, const FormatInfo&, uint32_t /*face*/, uint32_t /*level*/, const std::vector<uint8_t>& /*px*/,
                         uint32_t /*pitch*/, uint8_t& /*flags*/) {}
    // a draw's constants: the vertex registers as uploaded, DrawConstants::ext; src_blend 1 without blending
    virtual void Constants(float (*/*vsc*/)[4], float* /*ext*/, const Target* /*rt*/, uint32_t /*src_blend*/) {}
    // a target with range other than 1 is read, copied or presented
    virtual void Resolve(Context&, Target&) {}
    // a draw's screen x, screen = scale, center, texture mode: console pixels drawn at center + (x - center) * scale, a
    // vertex on the target's left or right edge kept there, and in texture mode (non zero) that vertex's first texture
    // coordinate scaled out from 0.5 by 1 / scale instead; screen[3] non zero squeezes every vertex, edges or not. vsc
    // the draw's vertex registers. Untouched (scale 1) draws as the console does. a: the draw's vertices, as the input
    // assembler reads them.
    virtual void ScreenX(const State&, const Assembled& /*a*/, const float (*/*vsc*/)[4], const Target* /*rt*/,
                         float* /*screen*/) {}
    // a draw's sub-pixel shift, in clip units (2 / width is one pixel across): jitter[0..1] are added to its clip
    // x and y times w, as temporal anti-aliasing shifts the view each frame. Left at 0, drawn where it is
    virtual void Jitter(const State&, bool /*pretransformed*/, const Target* /*rt*/, float* /*jitter*/) {}
    // the shape (width over height) the finished frame is shown at; aspect is the renderer's own choice
    virtual float PresentAspect(float aspect) { return aspect; }
    // false: the extension never changes the uploaded vertex registers or the bound state, so the renderer keeps
    // reusing them between draws
    virtual bool Edits() const { return true; }
    // each present: true while every frame is drawn anew (in play), so a draw whose shader or pipeline is still being
    // made in the background (async_shaders) may be left out until it is ready rather than the frame waiting
    virtual bool DeferShaders() { return false; }
};

inline std::unique_ptr<Extension> g_extension;

// before the backend is made
inline void SetExtension(std::unique_ptr<Extension> e) {
    g_extension = std::move(e);
    g_shader_hooks = g_extension ? g_extension->Shaders() : nullptr;
}

}  // namespace gpu
