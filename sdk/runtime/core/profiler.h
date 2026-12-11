#pragma once
// Sampling profiler (XBE_PERF set): F6 starts a profile, F6 again writes it to logs\profile_<time>.txt. The threads
// that registered are stopped about every millisecond and their host stacks walked; recompiled code is listed by the
// guest address of its function, other code by module and symbol. Each thread gets its own lists: the functions the
// samples stopped in (self) and those on the stacks (total).

namespace prof {

// the calling thread can be sampled, under this name
void RegisterThread(const char* name);
// F6: starts a profile, or ends the running one and writes it
void Toggle();

}  // namespace prof
