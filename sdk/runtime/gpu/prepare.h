#pragma once
// Work done for a draw ahead of the render thread, on the prep thread between it and the title (render_thread.cpp):
// the vertex assembly, the texcoord range test and the texture signatures, all pure reads of the state and of guest
// memory. The render thread takes them in place of its own when no guest memory was written since they were made.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>

#include "gpu/state.h"
#include "gpu/texture.h"
#include "gpu/vertex.h"

namespace gpu {

// counts writes to guest memory made outside the title's own code (read-backs, late copies, CPU surface copies),
// raised after each: a prepared draw made under another count may have read the memory half written
inline std::atomic<uint64_t> g_guest_writes{0};
inline void GuestWritten() { g_guest_writes.fetch_add(1, std::memory_order_acq_rel); }

// a stage's texture: what a header copy describes never changes, the signature holds while the writes count does
struct PreparedTexture {
    uint32_t header = 0;     // State::textures[stage] it was made for
    bool described = false;  // Describe's result
    TextureDesc desc;
    uint32_t total = 0;  // TotalSize(desc); 0 when not described
    uint64_t sig = 0;    // MemSigQuiet(desc.data, total) when total
};

// GPU upload memory the prep thread copies a draw's vertices and indices into, made by the backend (D3D12). A ring by
// position: the render thread tells it, at each submit, how far the draws it took reach and the fence value that
// submit signals; the prep thread reuses memory once the GPU's completed fence passes it
class PrepRing {
public:
    // completed: the GPU's completed fence value (any thread); it keeps what the ring's memory needs alive
    PrepRing(uint8_t* cpu, uint64_t gpu, uint64_t size, std::function<uint64_t()> completed)
        : cpu_(cpu), gpu_(gpu), size_(size), completed_(std::move(completed)) {}

    // the prep thread: n bytes, false when the GPU may still read the room they need
    bool Alloc(uint64_t n, uint64_t align, uint8_t*& cpu, uint64_t& gpu) {
        if (n > size_ / 8) return false;
        uint64_t o = (head_ + align - 1) & ~(align - 1);
        if (o % size_ + n > size_) o = (o / size_ + 1) * size_;  // not across the end
        if (o + n - tail_ > size_) {
            Reclaim();
            if (o + n - tail_ > size_) return false;
        }
        head_ = o + n;
        cpu = cpu_ + o % size_;
        gpu = gpu_ + o % size_;
        return true;
    }
    uint64_t Head() const { return head_; }  // the prep thread: past its last Alloc

    // the render thread: the submit signalling fence drew from the ring up to end
    void Submitted(uint64_t end, uint64_t fence) {
        std::lock_guard lock(m_);
        if (!pending_.empty() && pending_.back().end >= end) {
            pending_.back().fence = fence;  // nothing new from the ring: the later fence covers it too
            return;
        }
        pending_.push_back({end, fence});
    }

private:
    void Reclaim() {
        uint64_t done = completed_();
        std::lock_guard lock(m_);
        while (!pending_.empty() && pending_.front().fence <= done) {
            tail_ = std::max(tail_, pending_.front().end);
            pending_.pop_front();
        }
    }
    struct Pending {
        uint64_t end, fence;
    };
    uint8_t* cpu_;
    uint64_t gpu_, size_;
    std::function<uint64_t()> completed_;
    uint64_t head_ = 0, tail_ = 0;  // the prep thread's
    std::mutex m_;
    std::deque<Pending> pending_;
};

struct Prepared {
    bool valid = false;      // made: the rest holds
    uint64_t writes = 0;     // g_guest_writes before anything was read
    bool assembled = false;  // Assemble's result
    bool unit = false;       // AnyStageWraps && UnitTexcoords
    Assembled a;
    PreparedTexture tex[4];
    uint32_t rt_header = 0, zs_header = 0;  // SurfaceSize of State::rt and zs
    uint32_t rt_w = 0, rt_h = 0, zs_w = 0, zs_h = 0;
    // a.buffers and a.index_src copied into ring at vb_gpu and ib_gpu, when uploaded; ring_end: the ring's position
    // after this draw's room, whether used or not
    const PrepRing* ring = nullptr;
    uint64_t ring_end = 0;
    bool uploaded = false;
    uint64_t vb_gpu[16] = {};
    uint64_t ib_gpu = 0;
};

}  // namespace gpu
