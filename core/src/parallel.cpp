#include "firn/parallel.h"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#include <vector>

namespace firn::parallel {

int worker_count() {
    static const int n = [] {
        const unsigned hw = std::thread::hardware_concurrency();
        return static_cast<int>(std::clamp(hw == 0 ? 4u : hw, 1u, 16u));
    }();
    return n;
}

namespace detail {
namespace {

thread_local bool g_in_worker = false;

class Pool {
public:
    explicit Pool(int total_workers) : max_workers_(std::max(1, total_workers)) {
        const int bg = max_workers_ - 1;
        threads_.reserve(static_cast<size_t>(bg));
        for (int id = 1; id <= bg; ++id) {
            threads_.emplace_back([this, id] { worker_loop(id); });
        }
    }

    ~Pool() {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_ = true;
        }
        cv_.notify_all();
        for (std::thread& t : threads_) {
            if (t.joinable()) t.join();
        }
    }

    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;

    void run(int height, int bands, void (*fn)(void*, int, int), void* ctx) {
        if (bands <= 1 || g_in_worker) {
            fn(ctx, 0, height);
            return;
        }
        std::unique_lock<std::mutex> dispatch(dispatch_mtx_, std::try_to_lock);
        if (!dispatch.owns_lock()) {
            // Another thread already owns the pool: run inline rather than
            // blocking or oversubscribing.
            fn(ctx, 0, height);
            return;
        }

        std::exception_ptr caller_err;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            fn_ = fn;
            ctx_ = ctx;
            height_ = height;
            bands_ = bands;
            err_ = nullptr;
            remaining_.store(bands - 1, std::memory_order_relaxed);
            ++gen_;
        }
        cv_.notify_all();

        try {
            fn(ctx, 0, height / bands);
        } catch (...) {
            caller_err = std::current_exception();
        }

        if (remaining_.load(std::memory_order_acquire) != 0) {
            std::unique_lock<std::mutex> lk(mtx_);
            done_cv_.wait(lk, [this] { return remaining_.load(std::memory_order_acquire) == 0; });
        }

        std::exception_ptr worker_err = err_;
        err_ = nullptr;
        dispatch.unlock();

        if (caller_err) std::rethrow_exception(caller_err);
        if (worker_err) std::rethrow_exception(worker_err);
    }

private:
    void worker_loop(int id) {
        g_in_worker = true;
        uint64_t seen = 0;
        for (;;) {
            void (*fn)(void*, int, int) = nullptr;
            void* ctx = nullptr;
            int y0 = 0, y1 = 0;
            bool participate = false;
            {
                std::unique_lock<std::mutex> lk(mtx_);
                cv_.wait(lk, [this, seen] { return stop_ || gen_ != seen; });
                if (stop_) return;
                seen = gen_;
                if (id < bands_) {
                    participate = true;
                    fn = fn_;
                    ctx = ctx_;
                    y0 = height_ * id / bands_;
                    y1 = height_ * (id + 1) / bands_;
                }
            }
            if (!participate) continue;

            try {
                fn(ctx, y0, y1);
            } catch (...) {
                std::lock_guard<std::mutex> lk(mtx_);
                if (!err_) err_ = std::current_exception();
            }
            if (remaining_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                std::lock_guard<std::mutex> lk(mtx_);
                done_cv_.notify_one();
            }
        }
    }

    int max_workers_ = 1;
    std::vector<std::thread> threads_;
    std::mutex dispatch_mtx_;
    std::mutex mtx_;
    std::condition_variable cv_;
    std::condition_variable done_cv_;
    uint64_t gen_ = 0;
    bool stop_ = false;
    void (*fn_)(void*, int, int) = nullptr;
    void* ctx_ = nullptr;
    int height_ = 0;
    int bands_ = 0;
    std::atomic<int> remaining_{0};
    std::exception_ptr err_;
};

Pool& global_pool() {
    static Pool pool(worker_count());
    return pool;
}

}  // namespace

void run_bands(int height, size_t work_per_row, void (*fn)(void*, int, int), void* ctx) {
    const int workers = worker_count();
    constexpr size_t kMinParallelWork = 1u << 18;  // ~262k ops
    constexpr size_t kWorkPerBand = 1u << 17;      // ~131k ops per thread band
    const size_t total_work = static_cast<size_t>(height) * work_per_row;
    if (height <= 1 || workers <= 1 || g_in_worker || total_work < kMinParallelWork) {
        fn(ctx, 0, height);
        return;
    }
    const int useful = static_cast<int>(std::min<size_t>(static_cast<size_t>(workers), total_work / kWorkPerBand));
    const int bands = std::min({workers, height, std::max(1, useful)});
    global_pool().run(height, bands, fn, ctx);
}

}  // namespace detail
}  // namespace firn::parallel
