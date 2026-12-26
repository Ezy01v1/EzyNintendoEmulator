#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>

namespace ezy::n64 {

// Threads that help whoever calls run() with one piece of work in parts, several times a
// second. They sleep between pieces.
class RowPool {
public:
    explicit RowPool(unsigned helpers) {
        threads_.reserve(helpers);
        for (unsigned i = 0; i < helpers; ++i) threads_.emplace_back([this] { serve(); });
    }
    ~RowPool() {
        stop_ = true;
        ++piece_;
        piece_.notify_all();
        for (auto& t : threads_) t.join();
    }
    RowPool(const RowPool&) = delete;
    RowPool& operator=(const RowPool&) = delete;

    [[nodiscard]] unsigned parts() const { return static_cast<unsigned>(threads_.size()) + 1; }
    // work(0) to work(parts() - 1), in any order and at once; returns when all are done. `work`
    // must not throw.
    void run(const std::function<void(unsigned)>& work) {
        work_ = &work;
        left_ = parts();
        next_ = 0;  // from here on they take parts, also one that wakes up late from the last piece
        ++piece_;
        piece_.notify_all();
        take();
        // The others began at the same time: they are about to end.
        while (left_.load(std::memory_order_acquire) != 0) std::this_thread::yield();
    }

private:
    void take() {
        for (unsigned part = next_.fetch_add(1); part < parts(); part = next_.fetch_add(1)) {
            (*work_)(part);
            left_.fetch_sub(1, std::memory_order_release);
        }
    }
    void serve() {
        std::uint32_t seen = 0;
        for (;;) {
            piece_.wait(seen);
            seen = piece_.load();
            if (stop_) return;
            take();
        }
    }

    std::vector<std::thread> threads_;
    std::atomic<std::uint32_t> piece_{0};
    std::atomic<bool> stop_{false};
    std::atomic<unsigned> next_{~0u / 2}, left_{0};
    const std::function<void(unsigned)>* work_ = nullptr;
};

}  // namespace ezy::n64
