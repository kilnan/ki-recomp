#include "ki_pool.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
#include <immintrin.h>
#define KI_PAUSE() _mm_pause()
#elif defined(__aarch64__)
#define KI_PAUSE() __asm__ __volatile__("yield")
#else
#define KI_PAUSE() ((void)0)
#endif

namespace ki {

namespace {

// Workers spin for a while after each job (the renderer hands out many small ones per frame), then sleep.
class Pool {
public:
    explicit Pool(int threads) {
        for (int i = 1; i < threads; ++i) std::thread([this] { work(); }).detach();  // left running until exit
        workers_ = threads - 1;
    }
    int threads() const { return workers_ + 1; }

    void run(int n, int grain, const std::function<void(int, int)>& fn) {
        fn_ = &fn;
        n_ = n;
        chunk_ = std::max(grain, (n + 4 * threads() - 1) / (4 * threads()));
        next_.store(0, std::memory_order_relaxed);
        acked_.store(0, std::memory_order_relaxed);
        gen_.fetch_add(1, std::memory_order_seq_cst);
        if (sleeping_.load(std::memory_order_seq_cst)) {
            std::lock_guard<std::mutex> lock(mutex_);
            wake_.notify_all();
        }
        chunks();
        // Every worker takes part in every job (if only to find nothing left), so none can still be
        // reading this one's fields when the next is set up.
        while (acked_.load(std::memory_order_acquire) != workers_) KI_PAUSE();
    }

private:
    void chunks() {
        for (;;) {
            const int b = next_.fetch_add(chunk_, std::memory_order_relaxed);
            if (b >= n_) return;
            (*fn_)(b, std::min(n_, b + chunk_));
        }
    }
    void work() {
        uint64_t seen = 0;
        for (;;) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(4);
            int spins = 0;
            while (gen_.load(std::memory_order_acquire) == seen) {
                KI_PAUSE();
                if (++spins % 1024 == 0 && std::chrono::steady_clock::now() > until) {
                    std::unique_lock<std::mutex> lock(mutex_);
                    sleeping_.fetch_add(1, std::memory_order_seq_cst);
                    wake_.wait(lock, [&] { return gen_.load(std::memory_order_seq_cst) != seen; });
                    sleeping_.fetch_sub(1, std::memory_order_seq_cst);
                }
            }
            seen = gen_.load(std::memory_order_acquire);
            chunks();
            acked_.fetch_add(1, std::memory_order_release);
        }
    }

    const std::function<void(int, int)>* fn_ = nullptr;
    int n_ = 0, chunk_ = 1, workers_ = 0;
    std::atomic<int> next_{0}, acked_{0}, sleeping_{0};
    std::atomic<uint64_t> gen_{0};
    std::mutex mutex_;
    std::condition_variable wake_;
};

Pool& pool() {
    static Pool* p = [] {
        int n = static_cast<int>(std::thread::hardware_concurrency());
        n = std::clamp(n / 2, 1, 8);  // physical cores, roughly: the game itself, audio and the GPU driver need some too
        if (const char* e = std::getenv("KI_HD_THREADS")) n = std::clamp(std::atoi(e), 1, 64);
        return new Pool(n);  // never destroyed: its threads run until the process ends
    }();
    return *p;
}

}  // namespace

int pool_threads() { return pool().threads(); }

void parallel_for(int n, int grain, const std::function<void(int, int)>& fn) {
    if (n <= 0) return;
    Pool& p = pool();
    if (p.threads() < 2 || n < 2 * grain) {
        fn(0, n);
        return;
    }
    p.run(n, grain, fn);
}

}  // namespace ki
