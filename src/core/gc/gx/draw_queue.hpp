#pragma once

#include <cstdint>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include "gc/gx/primitives.hpp"
#include "gc/gx/transform.hpp"
#include "gc/gx/vertex_loader.hpp"

namespace ezy::gc::gx {

// One producer (CP), one consumer (XF, rasterization and the backend's own work). All guest
// memory reads happen on the producer.
class DrawQueue {
    struct Job {
        Backend::Work work;  // if set, all there is to do
        State xf;
        DrawState draw;
        CullMode cull{};
        std::vector<PrimitiveRange> ranges;
        std::vector<LoadedVertex> vertices;
    };
    Backend& backend_;
    std::vector<Job> jobs_ = std::vector<Job>(kJobs);
    std::mutex mutex_;
    std::condition_variable work_, space_;
    std::size_t head_ = 0, tail_ = 0, count_ = 0;
    std::uint64_t pushed_ = 0, awaited_ = 0;  // jobs, numbered from 1; the one wait() is for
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
                if (job.work) {
                    std::exchange(job.work, {})();
                } else {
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
            if (!count_ || count_ + 1 == jobs_.size() || pushed_ - count_ == awaited_) space_.notify_one();
        }
    }

    // The slot to fill. Unpublished until publish(), so filling it can overlap the worker.
    Job& reserve(std::unique_lock<std::mutex>& lock) {
        space_.wait(lock, [&] { return count_ < jobs_.size() || failure_; });
        if (failure_) std::rethrow_exception(failure_);
        return jobs_[tail_];
    }
    std::uint64_t publish() {
        if (failure_) std::rethrow_exception(failure_);
        tail_ = (tail_ + 1) % jobs_.size();
        if (++count_ == 1) work_.notify_one();
        return ++pushed_;
    }

public:
    // A frame arrives in bursts, and the worker catches up while the game computes the next one.
    static constexpr std::size_t kJobs = 512;

    explicit DrawQueue(Backend& backend) : backend_(backend), thread_([this] { consume(); }) {}
    ~DrawQueue() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        work_.notify_one();
        thread_.join();
    }

    void drain() { wait(0); }

    // Until the job with that number is done, or every one if it is 0.
    void wait(std::uint64_t number) {
        ScopedTimer timer(backend_.profile, &Profile::drain);
        std::unique_lock lock(mutex_);
        awaited_ = number ? number : pushed_;
        space_.wait(lock, [&] { return pushed_ - count_ >= awaited_ || failure_; });
        if (failure_) std::rethrow_exception(failure_);
    }

    std::uint64_t push(Backend::Work work) {
        std::unique_lock lock(mutex_);
        reserve(lock).work = std::move(work);
        return publish();
    }

    void push(const State& state, const DrawState& draw, CullMode cull,
              std::span<const PrimitiveRange> ranges, std::vector<LoadedVertex>& vertices) {
        ScopedTimer timer(backend_.profile, &Profile::enqueue);
        std::unique_lock lock(mutex_);
        auto& job = reserve(lock);
        lock.unlock();
        job.xf.copy_transform_from(state);
        job.draw = draw;
        job.cull = cull;
        job.ranges.assign(ranges.begin(), ranges.end());
        job.vertices.swap(vertices);
        vertices.clear();
        lock.lock();
        publish();
    }
};

}  // namespace ezy::gc::gx
