#pragma once
// Background work for the renderer (shader compiles, pipeline states) on a few low priority threads. A Job holds
// everything it reads and writes, so a worker never touches the renderer; the renderer takes the result on its own
// thread once Done. A job runs once, on whichever thread claims it first: the render thread runs a queued job itself
// (Wait) when a draw cannot go without it, rather than waiting for a worker to get to it.
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace gpu {

class Job {
public:
    virtual ~Job() = default;
    bool Done() const { return state_.load(std::memory_order_acquire) == kDone; }
    // runs it here unless another thread has, then returns once it is done
    void Wait();
    // a worker's: runs it unless another thread has claimed it
    void Run();

protected:
    virtual void Work() = 0;

private:
    static constexpr uint32_t kQueued = 0, kRunning = 1, kDone = 2;
    std::atomic<uint32_t> state_{kQueued};
};

class JobPool {
public:
    ~JobPool() { Stop(); }
    // threads made on the first Push
    void Push(std::shared_ptr<Job> j);
    // queued jobs are dropped (a Wait on one runs it), running ones finish; Push starts the threads again
    void Stop();

private:
    void Loop();
    std::mutex lock_;
    std::condition_variable wake_;
    std::deque<std::shared_ptr<Job>> queue_;
    std::vector<std::thread> threads_;
    bool stop_ = false;
};

}  // namespace gpu
