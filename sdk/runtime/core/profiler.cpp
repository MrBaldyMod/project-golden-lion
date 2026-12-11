// Sampling profiler (XBE_PERF), see profiler.h
#include "core/profiler.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "app/app.h"
#include "core/diag.h"
#include "core/log.h"
#include "cpu/x86_context.h"

namespace dispatch {
const X86FuncMapping* Mappings();  // cpu/dispatch.cpp
}

namespace prof {

namespace {

namespace fs = std::filesystem;

constexpr int kDepth = 64;       // host frames walked a sample
constexpr int kStackKey = 10;    // frames that tell one stack from another in the stacks list
constexpr size_t kTopSelf = 60;  // lines a list
constexpr size_t kTopTotal = 120;
constexpr size_t kTopStacks = 40;
constexpr size_t kTopLines = 80;

struct Reg {
    std::string name;
    HANDLE handle = nullptr;
    DWORD id = 0;
    ULONG_PTR lo = 0, hi = 0;  // its stack
};
std::mutex g_reg_lock;
std::vector<Reg> g_regs;

std::atomic<bool> g_on{false}, g_running{false};

// functions by the start of their host code: a key; recompiled code is its guest address with this bit
constexpr uint64_t kGuestBit = 1ull << 63;
constexpr uint64_t kNearBit = 1ull << 62;  // inside the DLL but not a mapped function's start: the one before it

struct Agg {
    uint64_t samples = 0;
    std::unordered_map<uint64_t, uint32_t> self, total;
    // by the address the sample was at in the executable's own code: the innermost frame there (a call into a
    // library or the driver counts at its call), for the lines list
    std::unordered_map<uint64_t, uint32_t> at;
    struct Stack {
        uint32_t count = 0;
        int depth = 0;
        uint64_t keys[kStackKey];
    };
    std::unordered_map<uint64_t, Stack> stacks;
};

struct Code {
    uintptr_t exe_lo = 0, exe_hi = 0;                 // the executable
    uintptr_t lo = 0, hi = 0;                         // the game code DLL
    std::vector<std::pair<uintptr_t, uint32_t>> map;  // host start, guest address, by host
};

Code MakeCode() {
    Code c;
    if (auto* exe = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr))) {
        auto* edos = reinterpret_cast<const IMAGE_DOS_HEADER*>(exe);
        auto* ent = reinterpret_cast<const IMAGE_NT_HEADERS*>(exe + edos->e_lfanew);
        c.exe_lo = reinterpret_cast<uintptr_t>(exe);
        c.exe_hi = c.exe_lo + ent->OptionalHeader.SizeOfImage;
    }
    const X86FuncMapping* m = dispatch::Mappings();
    if (!m) return c;
    HMODULE mod = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(m), &mod);
    if (!mod) return c;
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(mod);
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(reinterpret_cast<const uint8_t*>(mod) + dos->e_lfanew);
    c.lo = reinterpret_cast<uintptr_t>(mod);
    c.hi = c.lo + nt->OptionalHeader.SizeOfImage;
    for (; m->host; m++) {
        auto h = reinterpret_cast<uintptr_t>(m->host);
        if (h >= c.lo && h < c.hi) c.map.push_back({h, m->guest});
    }
    std::sort(c.map.begin(), c.map.end());
    return c;
}

uint64_t KeyOf(const Code& code, uint64_t start) {
    if (start < code.lo || start >= code.hi || code.map.empty()) return start;
    auto it = std::upper_bound(code.map.begin(), code.map.end(), std::pair<uintptr_t, uint32_t>{uintptr_t(start), ~0u});
    if (it == code.map.begin()) return start;
    --it;
    return kGuestBit | (it->first == start ? 0 : kNearBit) | it->second;
}

// the starts of the functions on a stopped thread's stack, innermost first
// pcs: each frame's address, a return address less one past the innermost
int Walk(HANDLE h, const Reg& r, uint64_t* out, uint64_t* pcs) {
    CONTEXT c{};
    c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    if (!GetThreadContext(h, &c)) return 0;
    int n = 0;
    while (n < kDepth && c.Rip) {
        DWORD64 pc = c.Rip, base = 0;
        // a return address may be just past its function's end
        PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(n ? pc - 1 : pc, &base, nullptr);
        pcs[n] = n ? pc - 1 : pc;
        out[n++] = f ? base + f->BeginAddress : pc;
        if (!f) {
            if (c.Rsp < r.lo || c.Rsp + 8 > r.hi) break;
            c.Rip = *reinterpret_cast<const DWORD64*>(c.Rsp);
            c.Rsp += 8;
        } else {
            PVOID handler = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, pc, f, &c, &handler, &frame, nullptr);
        }
        if (c.Rsp < r.lo || c.Rsp >= r.hi) break;
    }
    return n;
}

void Add(const Code& code, Agg& a, const uint64_t* starts, const uint64_t* pcs, int n) {
    if (!n) return;
    a.samples++;
    for (int i = 0; i < n; i++) {
        if (pcs[i] >= code.exe_lo && pcs[i] < code.exe_hi) {
            a.at[pcs[i]]++;
            break;
        }
    }
    uint64_t keys[kDepth];
    for (int i = 0; i < n; i++) keys[i] = KeyOf(code, starts[i]);
    a.self[keys[0]]++;
    for (int i = 0; i < n; i++) {
        bool seen = false;
        for (int j = 0; j < i && !seen; j++) seen = keys[j] == keys[i];
        if (!seen) a.total[keys[i]]++;
    }
    int d = std::min(n, kStackKey);
    uint64_t hash = 1469598103934665603ull;
    for (int i = 0; i < d; i++) hash = (hash ^ keys[i]) * 1099511628211ull;
    Agg::Stack& s = a.stacks[hash];
    if (!s.count) {
        s.depth = d;
        std::memcpy(s.keys, keys, sizeof(uint64_t) * size_t(d));
    }
    s.count++;
}

class Names {
public:
    explicit Names(const Code& code) : code_(code) {
        SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES);
        ok_ = SymInitializeW(GetCurrentProcess(), app::ExeDir().wstring().c_str(), TRUE);
    }
    ~Names() {
        if (ok_) SymCleanup(GetCurrentProcess());
    }
    std::string operator()(uint64_t key) {
        auto it = cache_.find(key);
        if (it != cache_.end()) return it->second;
        return cache_[key] = Make(key);
    }

    // function, source file and line of an address in the executable
    std::string Line(uint64_t pc) {
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
        auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        std::string out = ok_ && SymFromAddr(GetCurrentProcess(), pc, &disp, sym) ? sym->Name : "?";
        IMAGEHLP_LINE64 line{};
        line.SizeOfStruct = sizeof(line);
        DWORD ldisp = 0;
        if (ok_ && SymGetLineFromAddr64(GetCurrentProcess(), pc, &ldisp, &line)) {
            out += "  ";
            out += fs::path(line.FileName).filename().string();
            out += ":" + std::to_string(line.LineNumber);
        }
        return out;
    }

private:
    std::string Make(uint64_t key) {
        char out[320];
        if (key & kGuestBit) {
            std::snprintf(out, sizeof out, "game %08X%s", uint32_t(key), key & kNearBit ? " (inside)" : "");
            return out;
        }
        std::string mod = "?";
        HMODULE m = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(key), &m)) {
            wchar_t w[MAX_PATH];
            if (GetModuleFileNameW(m, w, MAX_PATH)) mod = fs::path(w).filename().string();
        }
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
        auto* sym = reinterpret_cast<SYMBOL_INFO*>(buf);
        sym->SizeOfStruct = sizeof(SYMBOL_INFO);
        sym->MaxNameLen = 255;
        DWORD64 disp = 0;
        if (ok_ && SymFromAddr(GetCurrentProcess(), key, &disp, sym)) {
            std::snprintf(out, sizeof out, "%s!%s%s", mod.c_str(), sym->Name, disp ? "+" : "");
        } else {
            std::snprintf(out, sizeof out, "%s+%llX", mod.c_str(),
                          (unsigned long long)(key - reinterpret_cast<uintptr_t>(m)));
        }
        return out;
    }
    const Code& code_;
    bool ok_ = false;
    std::unordered_map<uint64_t, std::string> cache_;
};

void List(FILE* f, const char* title, const std::unordered_map<uint64_t, uint32_t>& m, uint64_t samples, size_t top,
          Names& names) {
    std::vector<std::pair<uint32_t, uint64_t>> v;
    v.reserve(m.size());
    for (const auto& [k, n] : m) v.push_back({n, k});
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::fprintf(f, "  %s\n", title);
    for (size_t i = 0; i < v.size() && i < top; i++)
        std::fprintf(f, "    %6.2f%% %7u  %s\n", 100.0 * v[i].first / double(samples), v[i].first,
                     names(v[i].second).c_str());
}

void Write(const std::vector<Reg>& regs, const std::vector<Agg>& aggs, const Code& code, double seconds,
           uint64_t rounds) {
    std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &now);
    char name[64];
    std::strftime(name, sizeof name, "profile_%Y%m%d_%H%M%S.txt", &tm);
    fs::path dir = logx::Path().empty() ? fs::path(".") : fs::path(logx::Path()).parent_path();
    fs::path path = dir / name;
    FILE* f = std::fopen(path.string().c_str(), "w");
    if (!f) {
        LOGE("profile: cannot write %s", path.string().c_str());
        return;
    }
    Names names(code);
    std::fprintf(f, "profile: %.2f s, %llu rounds (%.0f a second)\n", seconds, (unsigned long long)rounds,
                 rounds / std::max(seconds, 1e-3));
    std::fprintf(f, "'game XXXXXXXX' is recompiled code by guest function; self = where samples stopped, total = on "
                    "the stack\n\n");
    std::vector<size_t> order(regs.size());
    for (size_t i = 0; i < order.size(); i++) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return aggs[a].samples > aggs[b].samples; });
    for (size_t i : order) {
        const Agg& a = aggs[i];
        if (!a.samples) continue;
        std::fprintf(f, "== thread %s: %llu samples\n", regs[i].name.c_str(), (unsigned long long)a.samples);
        List(f, "self", a.self, a.samples, kTopSelf, names);
        List(f, "total", a.total, a.samples, kTopTotal, names);
        {
            std::unordered_map<std::string, uint32_t> lines;
            for (const auto& [pc, n] : a.at) lines[names.Line(pc)] += n;
            std::vector<std::pair<uint32_t, const std::string*>> v;
            for (const auto& [l, n] : lines) v.push_back({n, &l});
            std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.first > y.first; });
            std::fprintf(f, "  lines (the executable's innermost frame: calls out count at the call)\n");
            for (size_t k = 0; k < v.size() && k < kTopLines; k++)
                std::fprintf(f, "    %6.2f%% %7u  %s\n", 100.0 * v[k].first / double(a.samples), v[k].first,
                             v[k].second->c_str());
        }
        std::vector<const Agg::Stack*> st;
        for (const auto& [h, s] : a.stacks) st.push_back(&s);
        std::sort(st.begin(), st.end(), [](const auto* x, const auto* y) { return x->count > y->count; });
        std::fprintf(f, "  stacks (innermost first, %d frames)\n", kStackKey);
        for (size_t k = 0; k < st.size() && k < kTopStacks; k++) {
            std::fprintf(f, "    %6.2f%% %6u ", 100.0 * st[k]->count / double(a.samples), st[k]->count);
            for (int j = 0; j < st[k]->depth; j++)
                std::fprintf(f, "%s%s", j ? " < " : "", names(st[k]->keys[j]).c_str());
            std::fprintf(f, "\n");
        }
        std::fprintf(f, "\n");
    }
    std::fclose(f);
    LOGR("profile: %.2f s written to %s", seconds, path.string().c_str());
}

void Sampler() {
    {
        using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
        if (auto set = reinterpret_cast<SetDescription>(
                reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetThreadDescription"))))
            set(GetCurrentThread(), L"profiler");
    }
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    Code code = MakeCode();
    std::vector<Reg> regs;
    std::vector<Agg> aggs;
    uint64_t starts[kDepth], pcs[kDepth];
    uint64_t rounds = 0;
    auto t0 = std::chrono::steady_clock::now();
    while (g_on.load()) {
        {
            std::lock_guard lock(g_reg_lock);
            if (regs.size() != g_regs.size()) regs = g_regs;
        }
        aggs.resize(regs.size());
        for (size_t i = 0; i < regs.size(); i++) {
            const Reg& r = regs[i];
            if (WaitForSingleObject(r.handle, 0) == WAIT_OBJECT_0) continue;  // ended
            // nothing that takes a lock between the stop and the resume: the thread may hold it
            if (SuspendThread(r.handle) == DWORD(-1)) continue;
            int n = Walk(r.handle, r, starts, pcs);
            ResumeThread(r.handle);
            Add(code, aggs[i], starts, pcs, n);
        }
        rounds++;
        Sleep(1);
    }
    double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    Write(regs, aggs, code, seconds, rounds);
    g_running.store(false);
}

}  // namespace

void RegisterThread(const char* name) {
    if (!diag::Perf()) return;
    Reg r;
    r.name = name;
    r.id = GetCurrentThreadId();
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &r.handle,
                         THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
                         FALSE, 0))
        return;
    GetCurrentThreadStackLimits(&r.lo, &r.hi);
    std::lock_guard lock(g_reg_lock);
    g_regs.push_back(std::move(r));
}

void Toggle() {
    if (!diag::Perf()) return;
    if (g_on.load()) {
        g_on.store(false);
        LOGR("profile: stopped, writing");
        return;
    }
    if (g_running.exchange(true)) return;  // the last one is still being written
    g_on.store(true);
    LOGR("profile: started (F6 again to stop)");
    std::thread(Sampler).detach();
}

}  // namespace prof
