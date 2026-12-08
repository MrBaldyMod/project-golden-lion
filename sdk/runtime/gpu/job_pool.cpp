// background work for the renderer, see job_pool.h
#include "gpu/job_pool.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>

#include "core/hitch.h"

namespace gpu {

void Job::Wait() {
    Run();
    // another thread has it: wait for its kDone
    for (uint32_t s = state_.load(std::memory_order_acquire); s != kDone; s = state_.load(std::memory_order_acquire))
        state_.wait(s, std::memory_order_acquire);
}

void Job::Run() {
    uint32_t queued = kQueued;
    if (!state_.compare_exchange_strong(queued, kRunning, std::memory_order_acq_rel)) return;
    Work();
    state_.store(kDone, std::memory_order_release);
    state_.notify_all();
}

void JobPool::Push(std::shared_ptr<Job> j) {
    {
        std::lock_guard g(lock_);
        if (threads_.empty()) {
            stop_ = false;
            // a quarter of the cores, 1 to 4: the title and the render thread keep the rest
            unsigned n = std::clamp(std::thread::hardware_concurrency() / 4, 1u, 4u);
            for (unsigned i = 0; i < n; i++) threads_.emplace_back([this] { Loop(); });
        }
        queue_.push_back(std::move(j));
    }
    wake_.notify_one();
}

void JobPool::Stop() {
    std::vector<std::thread> threads;
    {
        std::lock_guard g(lock_);
        stop_ = true;
        queue_.clear();
        threads.swap(threads_);
    }
    wake_.notify_all();
    for (std::thread& t : threads) t.join();
}

void JobPool::Loop() {
    hitch::NameThread("shaders");
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        std::shared_ptr<Job> j;
        {
            std::unique_lock g(lock_);
            wake_.wait(g, [this] { return stop_ || !queue_.empty(); });
            if (stop_) return;
            j = std::move(queue_.front());
            queue_.pop_front();
        }
        j->Run();
    }
}

}  // namespace gpu
