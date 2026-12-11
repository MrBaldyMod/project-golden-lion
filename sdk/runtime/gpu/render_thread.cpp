// The Direct3D 12 backend on a thread of its own. The title's render thread records each call with what the console
// takes at call time (state changes, resource headers, indices, rects) and goes on; vertex, texture and surface memory
// are read when the draw runs, as the console's GPU reads them after the call returns. The XDK's fences, busy checks
// and locks wait for that. Between the two a prep thread does each draw's pure reads ahead (prepare.h) for a backend
// that takes them; XBE_PREP=0 leaves it out.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <smmintrin.h>

#include <algorithm>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iterator>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "app/app.h"
#include "core/diag.h"
#include "core/hitch.h"
#include "core/profiler.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "gpu/backend_common.h"
#include "gpu/prepare.h"
#include "gpu/simple_dirty.h"
#include "gpu/texture.h"
#include "gpu/vertex.h"
#include "kernel/kernel.h"
#include "core/snapshot.h"
#include "kernel/memory.h"

namespace gpu {

namespace {

// commands handed over at once, so the render thread keeps close behind and a wait is short
constexpr uint32_t kBatchCommands = 64;

// resource headers the render thread reads: common, data, lock, format, size
constexpr uint32_t kHeaderBytes = 20, kHeaderSlot = 32;
constexpr uint32_t kHeaderRing = 1u << 20;  // guest memory for header copies; a copy is renewed after half a ring

enum class WaitFor : uint8_t { ReadBack, Resource, Fence, Flush, Copy, Frame, Count };

enum class Op : uint8_t { State, Draw, Clear, Copy, Present, Sync, RecordLate, Flush, Gamma, ClearReport, GetReport };

struct Cmd {
    Op op;
    uint32_t a = 0, b = 0, c = 0, d = 0;
    float f = 0, g = 0;
    uint32_t data = 0, size = 0;  // bytes in Batch::bytes
    int32_t vs = -1, ps = -1;     // index in Batch::vs / ps: the shader changed
    Surface s1, s2;
};

struct Batch {
    uint64_t id = 0;
    std::vector<Cmd> cmds;
    std::vector<uint8_t> bytes;
    std::vector<std::shared_ptr<VertexShader>> vs;
    std::vector<std::shared_ptr<PixelShader>> ps;
    std::vector<Prepared> prepared;  // one per Op::Draw in order, while the prep thread runs for the backend
    size_t prepared_n = 0;
};

// the plain data in State, around its shader pointers and the resource headers (sent as copies); of the transforms only
// view, projection, texture and world are drawn with
struct Range {
    size_t off, len;
};
size_t At(const State& s, const void* p) { return size_t(static_cast<const uint8_t*>(p) - reinterpret_cast<const uint8_t*>(&s)); }
// the dirty group (simple_dirty.h) of each of StateRanges' ranges, in order; 0: compared every draw
constexpr uint32_t kRangeGroups[] = {kDirtyRsTss,     0,         kDirtyPscView,   kDirtyScissor,
                                     kDirtyTransform, kDirtyTransform, kDirtyTransform, kDirtyTail};

std::vector<Range> StateRanges() {
    static const State s;
    return {
        {At(s, &s.rs), At(s, &s.textures) - At(s, &s.rs)},  // simple goes by SendSimple
        {At(s, &s.index_buffer), At(s, &s.vs) - At(s, &s.index_buffer)},
        {At(s, &s.psc), At(s, &s.rt) - At(s, &s.psc)},  // vsc goes by SendVsc
        {At(s, &s.scissor_count), At(s, &s.transforms) - At(s, &s.scissor_count)},
        {At(s, &s.transforms[2]), 2 * sizeof(s.transforms[0])},
        {At(s, &s.transforms[16]), 4 * sizeof(s.transforms[0])},
        {At(s, &s.transforms[256]), sizeof(s.transforms[0])},
        {At(s, &s.material), sizeof(State) - At(s, &s.material)},
    };
}

// equal bytes, 16 at a time: most of the state is compared on every draw
bool Same(const uint8_t* a, const uint8_t* b, size_t n) {
    size_t i = 0;
    __m128i diff = _mm_setzero_si128();
    for (; i + 16 <= n; i += 16)
        diff = _mm_or_si128(diff, _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(a + i)),
                                                _mm_loadu_si128(reinterpret_cast<const __m128i*>(b + i))));
    if (!_mm_testz_si128(diff, diff)) return false;
    return i == n || !std::memcmp(a + i, b + i, n - i);
}

using Clock = std::chrono::steady_clock;
// the perf diagnostic's clock: read only while it runs
Clock::time_point PerfNow() { return diag::Perf() ? Clock::now() : Clock::time_point{}; }
uint64_t Ns(Clock::time_point t) { return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t).count()); }

class Threaded final : public Backend {
public:
    // live: inner follows the renderer setting and falls back to the others; renderer: the one inner is
    Threaded(std::unique_ptr<Backend> inner, bool live, app::Renderer renderer)
        : inner_(std::move(inner)), live_(live), renderer_(renderer), ranges_(StateRanges()) {
        state_.vsc_gen = 1;  // counted: a renderer may skip its own compare of vsc
        ring_ = mem::AllocSystem(kHeaderRing, 64);
        // the copies are the host's: a quick load leaves them as the header cache knows them
        if (ring_) mem::KeepOnRestore(ring_, kHeaderRing);
        cur_ = NewBatch();
        static const bool prep = [] {
            const char* v = std::getenv("XBE_PREP");
            return !v || std::strcmp(v, "0") != 0;
        }();
        prep_wanted_ = prep;
        prep_on_ = prep_wanted_ && inner_->TakesPrepared();
        std::thread([this] { Prep(); }).detach();
        std::thread([this] { Run(); }).detach();
    }
    ~Threaded() override {
        {
            std::lock_guard lock(m_);
            stop_ = true;
        }
        cv_.notify_all();
        std::unique_lock lock(m_);
        // at exit the worker may be gone mid-batch: then the inner backend is left, not freed under it
        if (!done_cv_.wait_for(lock, std::chrono::milliseconds(500), [&] { return exited_; })) (void)inner_.release();
    }

    bool Init(uint32_t width, uint32_t height) override {
        width_ = width;
        height_ = height;
        if (inner_->Init(width, height)) {
            Restarted();
            return true;
        }
        if (!live_) return false;
        LOGE("Renderer: %s could not be started", app::RendererName(renderer_));
        bool started = StartOther(renderer_);
        Restarted();
        return started;
    }

    void Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) override {
        auto t = PerfNow();
        SendState(s);
        Cmd c{Op::Draw};
        c.a = prim;
        c.b = start;
        c.c = count;
        if (indices) {
            c.d = 1;
            c.data = Put(indices, size_t(count) * 2);
        }
        cur_->cmds.push_back(c);
        for (uint32_t tex : s.textures) Use(tex);
        for (uint32_t pal : s.palettes) Use(pal);
        for (const auto& st : s.streams) Use(st.vb);
        Use(s.rt.header);
        Use(s.zs.header);
        Written(s.rt);
        if (cur_->cmds.size() >= kBatchCommands) Submit();
        if (diag::Perf()) g_perf_capture_ns += Ns(t);
    }

    void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z, uint32_t stencil) override {
        auto t = PerfNow();
        SendState(s);
        Cmd c{Op::Clear};
        c.a = count;
        c.b = flags;
        c.c = color;
        c.d = stencil;
        c.f = z;
        if (count && rects) {
            c.data = Put(rects, size_t(count) * 16);
            c.size = count * 16;
        }
        cur_->cmds.push_back(c);
        Use(s.rt.header);
        Use(s.zs.header);
        if (flags & kClearTarget) Written(s.rt);
        if (diag::Perf()) g_perf_capture_ns += Ns(t);
    }

    // rects and points are taken now; the copy itself, CPU or GPU, runs in order like the console's
    void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects, uint32_t dst_points,
              float src_kx, float src_ky) override {
        auto t = PerfNow();
        Cmd c{Op::Copy};
        c.a = count;
        c.f = src_kx;
        c.g = src_ky;
        c.b = count && src_rects ? Scratch(kernel::HostPtr(src_rects), count * 16) : 0;
        c.c = count && dst_points ? Scratch(kernel::HostPtr(dst_points), count * 8) : 0;
        c.s1 = src;
        c.s1.header = Header(src.header);
        c.s2 = dst;
        c.s2.header = Header(dst.header);
        cur_->cmds.push_back(c);
        Use(src.header);
        Use(dst.header);
        Written(dst);
        if (diag::Perf()) g_perf_capture_ns += Ns(t);
    }

    void Present(const Surface& front) override {
        auto t = PerfNow();
        Cmd c{Op::Present};
        c.s1 = front;
        c.s1.header = Header(front.header);
        cur_->cmds.push_back(c);
        Use(front.header);
        uint64_t id = Submit();
        if (diag::Perf()) g_perf_capture_ns += Ns(t);
        hitch::TitlePresent();
        if (diag::Perf()) {
            static Clock::time_point last = Clock::now();
            auto now = Clock::now();
            g_perf_title_ns += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now - last).count());
            g_perf_title_frames++;
            last = now;
        }
        // the title records one frame while the one before it draws, on the GPU too: a GPU bound frame rate then paces
        // the game like a frame rate cap, and the frame times the game measures match the frames shown
        Wait(last_present_, WaitFor::Frame, nullptr);
        if (presents_) inner_->WaitGpuFrame(presents_ - 1);
        presents_++;
        last_present_ = id;
        if (!live_) return;
        if (inner_->Lost()) {
            Recover();
        } else if (Renderer(app::Get().renderer) != renderer_) {
            SwapRenderer();
        }
    }

    void Sync(uint32_t data, uint32_t) override { ReadBack(data, false); }

    void SyncLate(uint32_t data) override {
        if (!inner_->DeliverLate(data)) {
            if (diag::Perf()) LOG_FIRST(16, "render thread: no finished copy of %08X for a NOOVERWRITE lock, reading it back now", data);
            written_.insert(data);
            ReadBack(data, true);
        }
        Cmd c{Op::RecordLate};
        c.a = data;
        cur_->cmds.push_back(c);
    }

    void Flush() override {
        cur_->cmds.push_back(Cmd{Op::Flush});
        Wait(Submit(), WaitFor::Flush, "flush");
    }

    void SetGamma(const uint8_t* ramp) override {
        ramp_.assign(ramp, ramp + 768);
        Cmd c{Op::Gamma};
        c.data = Put(ramp, 768);
        cur_->cmds.push_back(c);
    }

    void ClearReport() override { cur_->cmds.push_back(Cmd{Op::ClearReport}); }
    void GetReport(uint32_t report) override {
        Cmd c{Op::GetReport};
        c.a = report;
        cur_->cmds.push_back(c);
    }

    uint32_t Fence() override { return uint32_t(cur_->id); }
    bool FencePending(uint32_t fence) override { return fence > done_.load(); }
    void WaitFence(uint32_t fence) override { Wait(fence, WaitFor::Fence, "fence"); }
    bool Busy(uint32_t resource) override {
        auto it = last_use_.find(resource);
        return it != last_use_.end() && it->second > done_.load();
    }
    void WaitResource(uint32_t resource) override {
        auto it = last_use_.find(resource);
        if (it != last_use_.end()) Wait(it->second, WaitFor::Resource, "resource");
    }

private:
    // on the title's thread with the render thread idle: the title's own calls to inner_ (DeliverLate, WaitGpuFrame)
    // are on this thread too
    void SwapRenderer() {
        app::Renderer want = Renderer(app::Get().renderer);
        app::Renderer was = renderer_;
        Wait(Submit(), WaitFor::Flush, nullptr);
        LOGR("Renderer: %s to %s", app::RendererName(was), app::RendererName(want));
        inner_.reset();
        inner_ = CreateRenderer(want);
        if (!inner_->Init(width_, height_)) {
            LOGE("Renderer: %s could not be started, back to %s", app::RendererName(want), app::RendererName(was));
            inner_.reset();
            inner_ = CreateRenderer(was);
            if (!inner_->Init(width_, height_)) LOGE("Renderer: %s could not be started again", app::RendererName(was));
            want = was;
            app::Get().renderer = was;
            app::Save();
        }
        renderer_ = want;
        Restarted();
    }

    // the first renderer in order that starts, skip aside, and none an extension rules out; the settings keep it
    bool StartOther(app::Renderer skip) {
        for (app::Renderer r : {app::Renderer::D3D12, app::Renderer::D3D11, app::Renderer::Vulkan}) {
            if (r == skip || Renderer(r) != r) continue;
            inner_.reset();
            inner_ = CreateRenderer(r);
            if (!inner_->Init(width_, height_)) {
                LOGE("Renderer: %s could not be started", app::RendererName(r));
                continue;
            }
            LOGR("Renderer: %s in place of %s", app::RendererName(r), app::RendererName(skip));
            renderer_ = r;
            app::Get().renderer = r;
            app::Save();
            return true;
        }
        return false;
    }

    // the same renderer again only when none of the others starts
    void Recover() {
        app::Renderer lost = renderer_;
        LOGE("Renderer: %s lost the GPU", app::RendererName(lost));
        Wait(Submit(), WaitFor::Flush, nullptr);
        if (!StartOther(lost)) {
            inner_.reset();
            inner_ = CreateRenderer(lost);
            if (!inner_->Init(width_, height_)) LOGE("Renderer: %s could not be started again", app::RendererName(lost));
        }
        Restarted();
    }

    // the new renderer starts without the old one's targets: nothing it holds is newer than guest memory
    void Restarted() {
        if (!ramp_.empty()) inner_->SetGamma(ramp_.data());
        written_.clear();
        prep_on_ = prep_wanted_ && inner_->TakesPrepared();
        std::lock_guard lock(m_);
        uploads_ = prep_on_ ? inner_->PrepUploads() : nullptr;
    }

    Batch* NewBatch() {
        Batch* b;
        {
            std::lock_guard lock(m_);
            if (free_.empty()) {
                b = new Batch;
            } else {
                b = free_.back();
                free_.pop_back();
            }
        }
        b->id = ++next_id_;
        return b;
    }

    uint32_t Put(const void* p, size_t n) {
        size_t at = (cur_->bytes.size() + 3) & ~size_t(3);
        cur_->bytes.resize(at + n);
        std::memcpy(cur_->bytes.data() + at, p, n);
        return uint32_t(at);
    }

    void ReadBack(uint32_t data, bool late) {
        // only surfaces the GPU wrote since the last read-back hold anything newer than guest memory
        if (!written_.erase(data)) return;
        (late ? g_perf_sync_late : g_perf_sync_block)++;
        if (diag::Perf() && logged_.insert(uint64_t(data) << 1 | (late ? 1 : 0)).second)
            LOGI("render thread: read-back of %08X for %s", data, late ? "a NOOVERWRITE lock without a finished copy" : "a lock / BlockOnResource");
        Cmd c{Op::Sync};
        c.a = data;
        cur_->cmds.push_back(c);
        Wait(Submit(), WaitFor::ReadBack, "read-back");
    }

    // bytes the render thread reads through a guest address, in the header ring
    uint32_t Scratch(const void* p, uint32_t n) {
        uint32_t size = (n + kHeaderSlot - 1) & ~(kHeaderSlot - 1);
        if (ring_pos_ % kHeaderRing + size > kHeaderRing) ring_pos_ += kHeaderRing - ring_pos_ % kHeaderRing;
        uint32_t at = ring_ + uint32_t(ring_pos_ % kHeaderRing);
        ring_pos_ += size;
        std::memcpy(kernel::HostPtr(at), p, n);
        return at;
    }

    // the title's thread: a header's copy in the ring, by guest header (headers_), and the table in front of it
    struct HeaderCopy {
        uint32_t at = 0;
        uint64_t made = 0;  // ring_pos_ after it was written
        uint8_t bytes[kHeaderBytes];
    };
    struct RecentHeader {
        uint32_t key = 0, at = 0;
        uint64_t made = 0;
        uint8_t bytes[kHeaderBytes] = {};
        HeaderCopy* copy = nullptr;  // the map's, kept in step
    };

    // A header as it is now. The console's push buffer takes a texture's format and address, and a surface's or vertex
    // buffer's address, when they are set; the title points the same header elsewhere before the GPU gets there.
    uint32_t Header(uint32_t header) {
        if (!header || !ring_) return header;
        uint8_t now[kHeaderBytes];
        ReadHeader(header, now);
        return Lookup(header, now).at;
    }

    // vertex buffer, index buffer and palette headers are 12 bytes: reading 20 can run off the end of the heap
    static void ReadHeader(uint32_t header, uint8_t (&now)[kHeaderBytes]) {
        const uint32_t type = kernel::R32(header) & 0x70000;  // 0 vertex, 0x10000 index, 0x30000 palette
        std::memset(now, 0, kHeaderBytes);
        std::memcpy(now, kernel::HostPtr(header), type < 0x20000 || type == 0x30000 ? 12 : kHeaderBytes);
    }

    // Header for one of the state's slots (a stage, stream, target): most draws name the same header there as the
    // draw before, which this slot's own copy answers without the table
    struct SlotHeader {
        uint32_t key = 0, at = 0;
        uint64_t made = 0;
        uint8_t bytes[kHeaderBytes] = {};
    };
    uint32_t Header(SlotHeader& l, uint32_t header) {
        if (!header || !ring_) return header;
        uint8_t now[kHeaderBytes];
        ReadHeader(header, now);
        if (l.key == header && l.made && !std::memcmp(l.bytes, now, kHeaderBytes) &&
            ring_pos_ - l.made < kHeaderRing / 2)
            return l.at;
        const RecentHeader& r = Lookup(header, now);
        l.key = header;
        l.at = r.at;
        l.made = r.made;
        std::memcpy(l.bytes, now, kHeaderBytes);
        return l.at;
    }

    // the table's entry for a header, its copy renewed when the bytes changed or the copy is old
    const RecentHeader& Lookup(uint32_t header, const uint8_t (&now)[kHeaderBytes]) {
        // a hit compares with the table's own copy: the map's node is another cache miss
        RecentHeader& r = recent_headers_[RecentSlot(header)];
        if (r.key != header) {
            HeaderCopy& c = headers_[header];
            r.key = header;
            r.copy = &c;
            r.at = c.at;
            r.made = c.made;
            std::memcpy(r.bytes, c.bytes, kHeaderBytes);
        }
        if (r.made && !std::memcmp(r.bytes, now, kHeaderBytes) && ring_pos_ - r.made < kHeaderRing / 2) return r;
        HeaderCopy& c = *r.copy;
        c.at = Scratch(now, kHeaderBytes);
        c.made = ring_pos_;
        std::memcpy(c.bytes, now, kHeaderBytes);
        r.at = c.at;
        r.made = c.made;
        std::memcpy(r.bytes, now, kHeaderBytes);
        return r;
    }

    // a field of the render thread's State, when it differs from what was sent
    void Delta(const void* field, const void* value, size_t n) {
        uint8_t* sent = reinterpret_cast<uint8_t*>(&sent_) + At(sent_, field);
        if (Same(sent, static_cast<const uint8_t*>(value), n)) return;
        std::memcpy(sent, value, n);
        uint32_t head[2] = {uint32_t(At(sent_, field)), uint32_t(n)};
        size_t at = cur_->bytes.size();
        cur_->bytes.resize(at + 8 + n);
        std::memcpy(cur_->bytes.data() + at, head, 8);
        std::memcpy(cur_->bytes.data() + at + 8, value, n);
    }

    void DeltaRange(const Range& r, const uint8_t* now) {
        for (size_t off = r.off, end = r.off + r.len; off < end; off += 64)
            Delta(reinterpret_cast<const uint8_t*>(&sent_) + off, now + off, std::min<size_t>(64, end - off));
    }

    // simple whole, or only the pieces the title marked when its Direct3D layer marks every write
    void SendSimple(const State& s) {
        static_assert(sizeof(State::simple) == sizeof(g_simple_dirty) * 8 * kSimplePiece * sizeof(uint32_t));
        if (!g_simple_tracked) {
            DeltaRange({At(s, &s.simple), sizeof(s.simple)}, reinterpret_cast<const uint8_t*>(&s));
            return;
        }
        for (size_t w = 0; w < g_simple_dirty.size(); w++) {
            for (uint64_t bits = g_simple_dirty[w]; bits; bits &= bits - 1) {
                size_t first = (w * 64 + size_t(std::countr_zero(bits))) * kSimplePiece;
                Delta(&sent_.simple[first], &s.simple[first], kSimplePiece * sizeof(uint32_t));
            }
            g_simple_dirty[w] = 0;
        }
    }

    // vsc whole, or only the pieces the title marked
    void SendVsc(const State& s) {
        constexpr size_t kPieces = sizeof(State::vsc) / (kVscPiece * sizeof(State::vsc[0]));
        static_assert(kPieces <= 64);
        if (!g_vsc_tracked) {
            DeltaRange({At(s, &s.vsc), sizeof(s.vsc)}, reinterpret_cast<const uint8_t*>(&s));
            return;
        }
        for (uint64_t bits = g_vsc_dirty; bits; bits &= bits - 1) {
            size_t first = size_t(std::countr_zero(bits)) * kVscPiece;
            if (first < s.vsc.size()) Delta(&sent_.vsc[first], &s.vsc[first], kVscPiece * sizeof(s.vsc[0]));
        }
        g_vsc_dirty = 0;
    }

    // what changed since the last command, in 64 byte pieces
    void SendState(const State& s) {
        const uint8_t* now = reinterpret_cast<const uint8_t*>(&s);
        Cmd c{Op::State};
        size_t first = cur_->bytes.size();
        SendSimple(s);
        SendVsc(s);
        static_assert(std::size(kRangeGroups) == 8);
        // XBE_STATE_CHECK: the unmarked ranges are compared too, and a change found there (a write that was not
        // marked) is logged; the state sent stays right either way
        static const bool check = std::getenv("XBE_STATE_CHECK") != nullptr;
        for (size_t i = 0; i < ranges_.size(); i++) {
            uint32_t group = i < std::size(kRangeGroups) ? kRangeGroups[i] : 0;
            if (!g_state_tracked || !group || (g_state_dirty & group)) {
                DeltaRange(ranges_[i], now);
            } else if (check) {
                size_t before = cur_->bytes.size();
                DeltaRange(ranges_[i], now);
                static int logged = 0;
                if (cur_->bytes.size() != before && logged < 32) {
                    logged++;
                    LOGE("state check: range %zu (offset %zu) changed without its dirty mark", i, ranges_[i].off);
                }
            }
        }
        g_state_dirty = 0;
        std::array<uint32_t, 4> textures;
        for (size_t i = 0; i < 4; i++) textures[i] = Header(slot_tex_[i], s.textures[i]);
        Delta(&sent_.textures, &textures, sizeof(textures));
        std::array<uint32_t, 4> palettes;
        for (size_t i = 0; i < 4; i++) palettes[i] = Header(slot_pal_[i], s.palettes[i]);
        Delta(&sent_.palettes, &palettes, sizeof(palettes));
        auto streams = s.streams;
        for (size_t i = 0; i < streams.size(); i++) streams[i].vb = Header(slot_stream_[i], streams[i].vb);
        Delta(&sent_.streams, &streams, sizeof(streams));
        Surface rt = s.rt, zs = s.zs;
        rt.header = Header(slot_rt_, rt.header);
        zs.header = Header(slot_zs_, zs.header);
        Delta(&sent_.rt, &rt, sizeof(rt));
        Delta(&sent_.zs, &zs, sizeof(zs));
        if (s.vs.get() != sent_.vs.get()) {
            sent_.vs = s.vs;
            c.vs = int32_t(cur_->vs.size());
            cur_->vs.push_back(s.vs);
        }
        if (s.ps.get() != sent_.ps.get()) {
            sent_.ps = s.ps;
            c.ps = int32_t(cur_->ps.size());
            cur_->ps.push_back(s.ps);
        }
        if (cur_->bytes.size() == first && c.vs < 0 && c.ps < 0) return;
        c.data = uint32_t(first);
        c.size = uint32_t(cur_->bytes.size() - first);
        cur_->cmds.push_back(c);
    }

    // resources by guest header: the batch that last read them
    void Use(uint32_t header) {
        if (!header) return;
        Recent<uint64_t>& r = recent_uses_[RecentSlot(header)];
        if (r.key != header) r = {header, &last_use_[header]};
        *r.value = cur_->id;
    }
    void Written(const Surface& s) {
        if (s.header) written_.insert(mem::VirtualFromPhysical(s.data));
    }

    uint64_t Submit() {
        uint64_t id = cur_->id;
        {
            std::lock_guard lock(m_);
            queue_.push_back(cur_);
        }
        cv_.notify_one();
        cur_ = NewBatch();
        return id;
    }

    void Wait(uint64_t id, WaitFor kind, const char* why) {
        if (!id || done_.load() >= id) return;
        if (id >= cur_->id) id = Submit();
        auto t = Clock::now();
        {
            static const char* const kinds[] = {"read-back", "resource", "fence", "flush", "copy", "next frame"};
            hitch::Scope hs(hitch::Kind::TitleWait);
            hs.Text("%s", why ? why : size_t(kind) < std::size(kinds) ? kinds[size_t(kind)] : "?");
            std::unique_lock lock(m_);
            done_cv_.wait(lock, [&] { return done_.load() >= id; });
        }
        uint64_t ns = Ns(t);
        g_perf_wait_ns += ns;
        g_perf_wait_kind_ns[size_t(kind)] += ns;
        if (why) {
            g_perf_waits++;
            if (diag::Perf()) LOG_FIRST(32, "render thread: the title waited %.2f ms for a %s", ns / 1e6, why);
        }
    }

    void Run() {
        using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
        if (auto set = reinterpret_cast<SetDescription>(
                reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"))))
            set(GetCurrentThread(), L"render");
        hitch::NameThread("render");
        prof::RegisterThread("render");
        for (;;) {
            Batch* b;
            {
                std::unique_lock lock(m_);
                auto idle = Clock::now();
                ready_cv_.wait(lock, [&] { return prep_exited_ || !ready_.empty(); });
                if (diag::Perf()) g_perf_render_idle_ns += Ns(idle);
                if (ready_.empty()) break;
                b = ready_.front();
                ready_.pop_front();
            }
            draw_n_ = 0;
            for (const Cmd& c : b->cmds) Execute(*b, c);
            uint64_t id = b->id;
            TrimPrepared(*b);
            b->prepared_n = 0;
            b->cmds.clear();
            b->bytes.clear();
            b->vs.clear();
            b->ps.clear();
            {
                std::lock_guard lock(m_);
                free_.push_back(b);
                done_.store(id);
            }
            done_cv_.notify_all();
        }
        std::lock_guard lock(m_);
        exited_ = true;
        done_cv_.notify_all();
    }

    // a recycled batch keeps its Prepared buffers for the next draws, but not those a rare big draw grew
    static void TrimPrepared(Batch& b) {
        constexpr size_t kKeepBytes = 256 << 10;
        for (size_t i = 0; i < b.prepared_n; i++) {
            Assembled& a = b.prepared[i].a;
            size_t bytes = a.vertices.capacity() * sizeof(float) + a.indices.capacity() * sizeof(uint32_t);
            for (const auto& g : a.gathered) bytes += g.capacity();
            if (bytes > kKeepBytes) a = Assembled{};
        }
    }

    // the next draw's Prepared, written by the prep thread's core: the parts the render thread reads first
    static void Prefetch(const Prepared& p) {
        auto at = [](const void* q) { _mm_prefetch(static_cast<const char*>(q), _MM_HINT_T0); };
        at(&p);
        at(&p.a.vertex_count);
        at(&p.a.elements[0]);
        at(&p.a.elements[8]);
        at(&p.a.buffers[0]);
        at(&p.a.index_src);
        at(&p.tex[0]);
        at(&p.tex[2]);
        at(&p.rt_header);
    }

    // an Op::State's changes into a State
    static void ApplyState(State& state, const Batch& b, const Cmd& c) {
        const uint8_t* data = b.bytes.data() + c.data;
        uint8_t* s = reinterpret_cast<uint8_t*>(&state);
        static const size_t vsc_lo = At(state, &state.vsc), vsc_hi = vsc_lo + sizeof(state.vsc);
        bool vsc = false;
        for (const uint8_t* p = data; p < data + c.size;) {
            uint32_t head[2];
            std::memcpy(head, p, 8);
            std::memcpy(s + head[0], p + 8, head[1]);
            vsc |= head[0] < vsc_hi && head[0] + head[1] > vsc_lo;
            p += 8 + head[1];
        }
        if (vsc) state.vsc_gen++;
        if (c.vs >= 0) state.vs = b.vs[size_t(c.vs)];
        if (c.ps >= 0) state.ps = b.ps[size_t(c.ps)];
    }

    // the prep thread: batches from the title, each draw's pure reads made, then on to the render thread
    void Prep() {
        using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
        if (auto set = reinterpret_cast<SetDescription>(
                reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"))))
            set(GetCurrentThread(), L"render prep");
        hitch::NameThread("render prep");
        prof::RegisterThread("render prep");
        for (;;) {
            Batch* b;
            {
                std::unique_lock lock(m_);
                cv_.wait(lock, [&] { return stop_ || !queue_.empty(); });
                if (queue_.empty()) break;
                b = queue_.front();
                queue_.pop_front();
                if (prep_ring_ != uploads_) prep_ring_ = uploads_;
            }
            auto t = Clock::now();
            PrepareBatch(*b);
            if (diag::Perf()) g_perf_prep_busy_ns += Ns(t);
            {
                std::lock_guard lock(m_);
                ready_.push_back(b);
            }
            ready_cv_.notify_one();
        }
        {
            std::lock_guard lock(m_);
            prep_exited_ = true;
        }
        ready_cv_.notify_all();
    }

    void PrepareBatch(Batch& b) {
        b.prepared_n = 0;
        bool on = prep_on_.load(std::memory_order_relaxed);
        if (on && b.prepared.capacity() < kBatchCommands) b.prepared.reserve(kBatchCommands);
        for (const Cmd& c : b.cmds) {
            switch (c.op) {
                case Op::State: ApplyState(prep_state_, b, c); break;
                case Op::Draw: {
                    if (!on) break;
                    if (b.prepared_n == b.prepared.size()) b.prepared.emplace_back();
                    PrepareDraw(b.prepared[b.prepared_n++], c.a, c.b, c.c, c.d ? b.bytes.data() + c.data : nullptr);
                    break;
                }
                case Op::Present: prep_sigs_.clear(); break;  // the renderer checks each texture once a frame
                default: break;
            }
        }
    }

    void PrepareDraw(Prepared& p, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) {
        const State& s = prep_state_;
        p.valid = false;
        p.uploaded = false;
        p.ring = nullptr;
        if (SpriteOnStage3(s, prim)) return;  // drawn with another state
        p.writes = g_guest_writes.load(std::memory_order_acquire);
        p.assembled = Assemble(s, prim, start, count, indices, p.a);
        p.unit = p.assembled && AnyStageWraps(s) && UnitTexcoords(p.a);
        for (size_t i = 0; i < 4; i++) {
            PreparedTexture& t = p.tex[i];
            t = {};
            t.header = s.textures[i];
            t.described = t.header && Describe(t.header, t.desc);
            if (!t.described) continue;
            t.total = TotalSize(t.desc);
            if (!t.total) continue;
            SigMemo& m = prep_sigs_[uint64_t(t.total) << 32 | t.desc.data];
            if (!m.made || m.writes != p.writes) {
                m.sig = MemSigQuiet(t.desc.data, t.total);
                m.writes = p.writes;
                m.made = true;
            }
            t.sig = m.sig;
        }
        Upload(p);
        p.rt_header = s.rt.header;
        p.zs_header = s.zs.header;
        SurfaceSize(s.rt, p.rt_w, p.rt_h);
        SurfaceSize(s.zs, p.zs_w, p.zs_h);
        p.valid = true;
    }

    // the draw's vertices and indices into the backend's upload ring, all or none
    void Upload(Prepared& p) {
        PrepRing* ring = prep_ring_.get();
        p.uploaded = false;
        p.ring = ring;
        if (!ring) return;
        const Assembled& a = p.a;
        if (p.assembled) {
            bool ok = true;
            uint8_t* cpu;
            for (uint32_t i = 0; i < a.buffer_count && ok; i++) {
                const VertexBuffer& vb = a.buffers[i];
                ok = ring->Alloc(vb.bytes, 16, cpu, p.vb_gpu[i]);
                if (ok) std::memcpy(cpu, vb.src, vb.bytes);
            }
            if (ok && a.index_count) {
                uint32_t bytes = a.index_count * (a.index16 ? 2 : 4);
                ok = ring->Alloc(bytes, 4, cpu, p.ib_gpu);
                if (ok) std::memcpy(cpu, a.index_src, bytes);
            }
            p.uploaded = ok;
        }
        p.ring_end = ring->Head();
    }

    void Execute(const Batch& b, const Cmd& c) {
        const uint8_t* data = b.bytes.data() + c.data;
        switch (c.op) {
            case Op::State: ApplyState(state_, b, c); break;
            case Op::Draw: {
                size_t n = draw_n_++;
                if (n + 1 < b.prepared_n) Prefetch(b.prepared[n + 1]);
                inner_->SetPrepared(n < b.prepared_n ? &b.prepared[n] : nullptr);
                inner_->Draw(state_, c.a, c.b, c.c, c.d ? data : nullptr);
                inner_->SetPrepared(nullptr);
                break;
            }
            case Op::Clear: inner_->Clear(state_, c.a, c.size ? data : nullptr, c.b, c.c, c.f, c.d); break;
            case Op::Copy: inner_->Copy(c.s1, c.s2, c.a, c.b, c.c, c.f, c.g); break;
            case Op::Present: inner_->Present(c.s1); break;
            case Op::Sync: inner_->Sync(c.a, 0); break;
            case Op::RecordLate: inner_->RecordLate(c.a); break;
            case Op::Flush: inner_->Flush(); break;
            case Op::Gamma: inner_->SetGamma(data); break;
            case Op::ClearReport: inner_->ClearReport(); break;
            case Op::GetReport: inner_->GetReport(c.a); break;
        }
    }

    std::unique_ptr<Backend> inner_;
    bool live_;
    app::Renderer renderer_;
    uint32_t width_ = 0, height_ = 0;  // the guest size Init had, for a renderer swapped in
    std::vector<Range> ranges_;

    // the title's thread
    std::unordered_map<uint32_t, HeaderCopy> headers_;
    std::vector<uint8_t> ramp_;  // the game's last gamma ramp, given again to a swapped in renderer
    // the last few lookups, in front of the maps (their elements stay put)
    template <typename T>
    struct Recent {
        uint32_t key = 0;
        T* value = nullptr;
    };
    // a frame's few thousand vertex buffers (D-Day's beach) fit, 64 missed nearly always; slots by a multiplicative
    // hash of the address: headers laid out at a regular stride (a mesh's pieces) share low bits
    static constexpr uint32_t kRecentBits = 13, kRecent = 1u << kRecentBits;
    static uint32_t RecentSlot(uint32_t header) { return (header * 2654435761u) >> (32 - kRecentBits); }
    std::array<RecentHeader, kRecent> recent_headers_{};
    std::array<SlotHeader, 4> slot_tex_{}, slot_pal_{};
    std::array<SlotHeader, 16> slot_stream_{};
    SlotHeader slot_rt_, slot_zs_;
    std::array<Recent<uint64_t>, kRecent> recent_uses_{};
    uint32_t ring_ = 0;
    uint64_t ring_pos_ = 0;
    Batch* cur_ = nullptr;
    State sent_;  // the state as the render thread will have it
    std::unordered_map<uint32_t, uint64_t> last_use_;
    std::unordered_set<uint32_t> written_;  // surfaces drawn since their last read-back, by data address
    std::unordered_set<uint64_t> logged_;   // perf diagnostic: read-backs named once, by address and kind
    uint64_t next_id_ = 0, last_present_ = 0;
    uint64_t presents_ = 0;

    // the render thread
    State state_;
    size_t draw_n_ = 0;  // Op::Draws run in the batch, its Prepared index

    // the prep thread
    struct SigMemo {
        uint64_t sig = 0, writes = 0;
        bool made = false;
    };
    State prep_state_;
    std::shared_ptr<PrepRing> prep_ring_;  // a copy of uploads_, taken with each batch
    std::unordered_map<uint64_t, SigMemo> prep_sigs_;  // this frame's, by size << 32 | address
    bool prep_wanted_ = true;
    std::atomic<bool> prep_on_{false};

    std::mutex m_;
    std::condition_variable cv_, ready_cv_, done_cv_;
    std::deque<Batch*> queue_;  // title to prep thread
    std::deque<Batch*> ready_;  // prep to render thread
    std::shared_ptr<PrepRing> uploads_;  // the renderer's upload ring for the prep thread, set with the render thread idle
    std::vector<Batch*> free_;
    std::atomic<uint64_t> done_{0};
    bool stop_ = false, prep_exited_ = false, exited_ = false;
};

}  // namespace

std::unique_ptr<Backend> CreateThreadedBackend(std::unique_ptr<Backend> inner) {
    return std::make_unique<Threaded>(std::move(inner), false, app::Renderer::D3D12);
}

std::unique_ptr<Backend> CreateThreadedBackend(std::unique_ptr<Backend> inner, app::Renderer renderer) {
    return std::make_unique<Threaded>(std::move(inner), true, renderer);
}

}  // namespace gpu
