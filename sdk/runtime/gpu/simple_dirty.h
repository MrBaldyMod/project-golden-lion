#pragma once
#include <array>
#include <cstdint>

// State::simple pieces the title wrote since the render thread was last sent them, a bit per 16 states (64 bytes), so
// the 8 KB of them is not compared every draw. Only a Direct3D layer that marks every write sets g_simple_tracked; a
// title's own copy that does not mark keeps the whole compare.
namespace gpu {

constexpr uint32_t kSimplePiece = 16;
inline std::array<uint64_t, 2> g_simple_dirty = {~0ull, ~0ull};
inline bool g_simple_tracked = false;

inline void MarkSimple(uint32_t index) {
    uint32_t piece = index / kSimplePiece;
    g_simple_dirty[piece / 64] |= 1ull << (piece % 64);
}

// State::vsc the same way: a bit per 4 registers (64 bytes); every vertex constant write in the Direct3D layer marks
// its register when g_vsc_tracked is set
constexpr uint32_t kVscPiece = 4;
inline uint64_t g_vsc_dirty = ~0ull;
inline bool g_vsc_tracked = false;

inline void MarkVsc(uint32_t reg) { g_vsc_dirty |= 1ull << (reg / kVscPiece % 64); }

// The rest of State in groups (the render thread's ranges), a bit each; g_state_tracked as above
enum : uint32_t {
    kDirtyRsTss = 1,      // rs, tss
    kDirtyPscView = 2,    // psc, viewport
    kDirtyScissor = 4,    // scissor_count, scissors
    kDirtyTransform = 8,  // transforms
    kDirtyTail = 16,      // material, lights, light_enable, ss_offset, zscale
};
inline uint32_t g_state_dirty = ~0u;
inline bool g_state_tracked = false;

inline void MarkState(uint32_t bits) { g_state_dirty |= bits; }

// everything sent again: a new or restored device, or a write that touches more than it marks
inline void MarkAllSimple() {
    g_simple_dirty = {~0ull, ~0ull};
    g_vsc_dirty = ~0ull;
    g_state_dirty = ~0u;
}

}  // namespace gpu
