#include "core/gpu/pool.h"

#include <atomic>
#include <bit>
#include <cstdlib>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vector>

#include "core/gpu/raster.h"

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
#include <immintrin.h>
#define GM_PAUSE() _mm_pause()
#else
#define GM_PAUSE() ((void)0)
#endif
#ifdef _WIN32
#include <windows.h>
#define GM_YIELD() SwitchToThread()
#else
#define GM_YIELD() std::this_thread::yield()
#endif

namespace pica {

namespace {

// The processors this process may run on, and the cores they belong to.
void processors(unsigned& logical, unsigned& cores) {
    logical = cores = std::max(1u, std::thread::hardware_concurrency());
#ifdef _WIN32
    DWORD_PTR process = 0, system = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &process, &system) || !process) return;
    logical = cores = unsigned(std::popcount(u64(process)));
    if (GetActiveProcessorGroupCount() != 1) return;  // (more than 64 processors: counted as they are)
    DWORD size = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &size);
    std::vector<u8> buf(size);
    if (!size || !GetLogicalProcessorInformationEx(RelationProcessorCore, (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*)buf.data(), &size)) return;
    unsigned n = 0;
    for (DWORD at = 0; at < size;) {
        const auto* p = (const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*)(buf.data() + at);
        if (p->Processor.GroupMask[0].Mask & process) n++;
        at += p->Size;
    }
    if (n) cores = n;
#endif
}

// Waits until ready() holds: spinning at first, then letting other threads run between the checks, so a worker that
// was taken off its processor gets it back to finish.
template <typename F> void waitUntil(F ready) {
    for (int spins = 0; !ready();) {
        if (++spins < 2000) GM_PAUSE();
        else GM_YIELD();
    }
}

struct Pool {
    std::vector<std::thread> threads;
    std::atomic<u64> generation{0};
    std::atomic<int> next{0}, done{0}, active{0};
    // True while a run takes workers. A worker counts itself in `active` first and only then looks at `open`; the
    // caller sets up a run only while `active` is 0 and `open` is false. So a worker that wakes late (after its run
    // ended, or while the next one is being set up) either finds the gate closed and leaves, or joins the run that is
    // open at that moment, with that run's task and count; it never calls a task that is gone. These checks are
    // sequentially consistent on both sides, so neither can miss the other.
    std::atomic<bool> open{false};
    int count = 0;
    int spin = 4000;  // pauses before a worker sleeps
    const std::function<void(int)>* task = nullptr;
    std::mutex m;
    std::condition_variable cv;

    void work() {
        for (;;) {
            const int i = next.fetch_add(1, std::memory_order_acq_rel);
            if (i >= count) return;
            (*task)(i);
            done.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    void loop() {
        u64 seen = 0;
        for (;;) {
            u64 g;
            int spins = 0;
            while ((g = generation.load(std::memory_order_acquire)) == seen) {
                if (++spins < spin) {
                    GM_PAUSE();
                    continue;
                }
                std::unique_lock l(m);
                cv.wait(l, [&] { return generation.load(std::memory_order_acquire) != seen; });
            }
            seen = g;
            active.fetch_add(1, std::memory_order_seq_cst);
            if (open.load(std::memory_order_seq_cst)) work();
            active.fetch_sub(1, std::memory_order_release);
        }
    }

    // With the graphics card drawing, one thread per core: the second thread of a core adds little to this work and
    // takes time from the game's thread. The software rasterizer uses them all. On a PC with few processors the
    // workers sleep sooner, so they do not hold up the game's thread.
    Pool() {
        unsigned logical = 1, cores = 1;
        processors(logical, cores);
        const unsigned n = hwRenderer() ? cores : logical;
        unsigned workers = std::min(n - 1, 15u);
        if (const char* e = getenv("GM_THREADS")) workers = unsigned(std::max(1, atoi(e))) - 1;
        if (logical <= 4) spin = 500;
        for (unsigned k = 0; k < workers; k++) threads.emplace_back([this] { loop(); });
        for (auto& t : threads) t.detach();
        logf("pool: %u worker threads besides the game's (%u logical processors, %u cores)", workers, logical, cores);
    }
};

Pool& pool() {
    static Pool* p = new Pool;
    return *p;
}

}  // namespace

int workerCount() { return int(pool().threads.size()) + 1; }

void parallelFor(int count, const std::function<void(int)>& task) {
    if (count <= 0) return;
    if (count == 1) {
        task(0);
        return;
    }
    Pool& p = pool();
    // No worker may still be inside the previous run while this one is set up (see Pool::open).
    waitUntil([&] { return !p.active.load(std::memory_order_seq_cst); });
    p.task = &task;
    p.count = count;
    p.done.store(0, std::memory_order_relaxed);
    p.next.store(0, std::memory_order_relaxed);
    p.open.store(true, std::memory_order_seq_cst);  // (also hands the four values above to the workers)
    {
        std::lock_guard l(p.m);
        p.generation.fetch_add(1, std::memory_order_acq_rel);
    }
    p.cv.notify_all();
    p.work();
    waitUntil([&] { return p.done.load(std::memory_order_acquire) >= count; });
    p.open.store(false, std::memory_order_seq_cst);
}

}  // namespace pica
