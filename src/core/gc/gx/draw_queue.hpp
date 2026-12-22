#pragma once

#include <array>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>

#include "gc/gx/primitives.hpp"
#include "gc/gx/transform.hpp"
#include "gc/gx/vertex_loader.hpp"

namespace ezy::gc::gx {

// One producer (CP), one consumer (XF and rasterization). All guest memory reads
// happen on the producer. Resource mutations and EFB operations wait for drain().
class DrawQueue {
    struct Job {
        State xf;
        DrawState draw;
        CullMode cull{};
        std::vector<PrimitiveRange> ranges;
        std::vector<LoadedVertex> vertices;
    };
    Backend& backend_;
    std::array<Job, 16> jobs_;
    std::mutex mutex_;
    std::condition_variable work_, space_;
    std::size_t head_ = 0, tail_ = 0, count_ = 0;
    bool stopping_ = false;
    std::exception_ptr failure_;
    std::thread thread_;

    void consume() {
        std::vector<ClipVertex> clip, triangles;
        std::unique_lock lock(mutex_);
        for (;;) {
            work_.wait(lock, [&] { return count_ || stopping_; });
            if (!count_) return;
            auto& job = jobs_[head_];
            lock.unlock();
            try {
                {
                    ScopedTimer timer(backend_.profile, &Profile::transform);
                    clip = transform(job.xf, job.vertices, std::move(clip));
                }
                {
                    ScopedTimer timer(backend_.profile, &Profile::assemble);
                    triangles = assemble_batch(job.ranges, clip, job.cull, std::move(triangles));
                }
                if (!triangles.empty()) {
                    ScopedTimer timer(backend_.profile, &Profile::draw);
                    backend_.draw(job.draw, triangles);
                }
            } catch (...) {
                lock.lock();
                failure_ = std::current_exception();
                space_.notify_one();
                return;
            }
            lock.lock();
            head_ = (head_ + 1) % jobs_.size();
            --count_;
            if (!count_ || count_ + 1 == jobs_.size()) space_.notify_one();
        }
    }

public:
    explicit DrawQueue(Backend& backend) : backend_(backend), thread_([this] { consume(); }) {}
    ~DrawQueue() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        work_.notify_one();
        thread_.join();
    }

    void drain() {
        ScopedTimer timer(backend_.profile, &Profile::drain);
        std::unique_lock lock(mutex_);
        space_.wait(lock, [&] { return !count_ || failure_; });
        if (failure_) std::rethrow_exception(failure_);
    }

    void push(const State& state, const DrawState& draw, CullMode cull,
              std::span<const PrimitiveRange> ranges, std::vector<LoadedVertex>& vertices) {
        ScopedTimer timer(backend_.profile, &Profile::enqueue);
        std::unique_lock lock(mutex_);
        space_.wait(lock, [&] { return count_ < jobs_.size() || failure_; });
        if (failure_) std::rethrow_exception(failure_);
        // The tail is unpublished until count_ increases, so copying can overlap the worker.
        auto& job = jobs_[tail_];
        lock.unlock();
        job.xf.copy_transform_from(state);
        job.draw = draw;
        job.cull = cull;
        job.ranges.assign(ranges.begin(), ranges.end());
        job.vertices.swap(vertices);
        vertices.clear();
        lock.lock();
        if (failure_) std::rethrow_exception(failure_);
        tail_ = (tail_ + 1) % jobs_.size();
        if (++count_ == 1) work_.notify_one();
    }
};

}  // namespace ezy::gc::gx
