#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "gc/gx/primitives.hpp"
#include "gc/gx/transform.hpp"
#include "gc/gx/vertex_loader.hpp"

namespace ezy::gc::gx {

// Producers (the CP; the Gekko for the backend's own work) and two consumers in a row: the loader decodes vertices, the drawer does XF,
// rasterization and the backend's own work. Guest memory is read by the producer and, only for
// vertices and only until wait_loaded(), by the loader.
class DrawQueue {
    struct Job {
        Backend::Work work;  // if set, all there is to do
        State xf;
        DrawState draw;
        CullMode cull{};
        RawBatch raw;  // for the loader, if it has commands
        std::vector<std::uint8_t> bytes;  // they, unless they are in MEM1
        std::vector<PrimitiveRange> ranges;
        std::vector<LoadedVertex> vertices;
    };
    Backend& backend_;
    std::vector<Job> jobs_ = std::vector<Job>(kJobs);
    std::mutex mutex_;
    std::mutex producer_;  // of a whole push()
    std::condition_variable work_, space_, done_, raw_, loaded_;
    std::size_t head_ = 0, tail_ = 0, count_ = 0;
    std::size_t next_raw_ = 0, unloaded_ = 0;  // the first job the loader has not passed; how many
    static constexpr auto kNone = ~std::uint64_t{0};
    std::uint64_t pushed_ = 0, awaited_ = kNone;  // jobs, numbered from 1; the first a wait() is for
    bool stopping_ = false;
    std::exception_ptr failure_;
    std::span<const std::uint8_t> mem1_;
    std::array<float, 3> last_normal_{};
    std::vector<std::vector<LoadedVertex>> spare_;  // used last, taken first: still in the cache
    std::thread thread_, loader_;

    void load() {
        std::unique_lock lock(mutex_);
        for (;;) {
            raw_.wait(lock, [&] { return unloaded_ || stopping_ || failure_; });
            if (!unloaded_ || failure_) return;
            auto& job = jobs_[next_raw_];
            if (!job.raw.commands.empty()) {
                if (!spare_.empty()) {
                    job.vertices.swap(spare_.back());
                    spare_.pop_back();
                }
                lock.unlock();
                try {
                    ScopedTimer timer(backend_.profile, &Profile::load_vertices);
                    job.vertices.clear();
                    job.ranges.clear();
                    job.xf.set_last_normal(last_normal_);
                    load_batch(job.raw, job.xf, mem1_, job.ranges, job.vertices);
                    last_normal_ = job.xf.last_normal();
                } catch (...) {
                    lock.lock();
                    fail();
                    return;
                }
                lock.lock();
            }
            next_raw_ = (next_raw_ + 1) % jobs_.size();
            if (unloaded_-- == count_) work_.notify_one();
            if (!unloaded_) loaded_.notify_all();
        }
    }

    // On a consumer, locked, in a handler.
    void fail() {
        if (!failure_) failure_ = std::current_exception();
        space_.notify_one();
        done_.notify_all();
        loaded_.notify_all();
        raw_.notify_one();
        work_.notify_one();
    }

    void consume() {
        std::vector<ClipVertex> clip;
        std::vector<std::uint32_t> triangles;
        std::unique_lock lock(mutex_);
        for (;;) {
            work_.wait(lock, [&] { return count_ > unloaded_ || (stopping_ && !count_) || failure_; });
            if (count_ == unloaded_ || failure_) return;
            auto& job = jobs_[head_];
            lock.unlock();
            try {
                if (job.work) {
                    std::exchange(job.work, {})();
                } else if (job.raw.commands.empty() || job.cull != CullMode::All || job.ranges.empty() ||
                           job.ranges.front().primitive >= static_cast<std::uint8_t>(Primitive::Lines)) {
                    {
                        ScopedTimer timer(backend_.profile, &Profile::transform);
                        clip = transform(job.xf, job.vertices, std::move(clip));
                    }
                    {
                        ScopedTimer timer(backend_.profile, &Profile::assemble);
                        triangles = assemble_indices(job.ranges, clip, job.cull, std::move(triangles));
                    }
                    if (!triangles.empty()) {
                        ScopedTimer timer(backend_.profile, &Profile::draw);
                        backend_.draw_indexed(job.draw, clip, triangles);
                    }
                }
            } catch (...) {
                lock.lock();
                fail();
                return;
            }
            lock.lock();
            if (!job.raw.commands.empty()) {
                job.raw = {};
                spare_.push_back(std::move(job.vertices));
            }
            head_ = (head_ + 1) % jobs_.size();
            --count_;
            if (count_ + 1 == jobs_.size()) space_.notify_one();
            if (pushed_ - count_ >= awaited_) {
                awaited_ = kNone;  // who still waits says so again
                done_.notify_all();
            }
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
        ++count_;
        if (loader_.joinable()) {
            if (++unloaded_ == 1) raw_.notify_one();
        } else if (count_ == 1) {
            work_.notify_one();
        }
        return ++pushed_;
    }

public:
    // A frame arrives in bursts, and the worker catches up while the game computes the next one.
    static constexpr std::size_t kJobs = 512;

    // With `mem1`, a view of it for another thread, push() also takes raw batches.
    explicit DrawQueue(Backend& backend, std::span<const std::uint8_t> mem1 = {})
        : backend_(backend), mem1_(mem1), thread_([this] { consume(); }) {
        if (!mem1.empty()) loader_ = std::thread([this] { load(); });
    }
    ~DrawQueue() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        work_.notify_one();
        raw_.notify_one();
        if (loader_.joinable()) loader_.join();
        thread_.join();
    }

    void drain() { wait(0); }

    // Until the job with that number is done, or every one if it is 0.
    void wait(std::uint64_t number) {
        ScopedTimer timer(backend_.profile, &Profile::drain);
        std::unique_lock lock(mutex_);
        if (!number) number = pushed_;
        while (pushed_ - count_ < number && !failure_) {
            awaited_ = std::min(awaited_, number);
            done_.wait(lock);
        }
        if (failure_) std::rethrow_exception(failure_);
    }

    // Until every raw batch so far has been read from MEM1.
    void wait_loaded() {
        ScopedTimer timer(backend_.profile, &Profile::drain);
        std::unique_lock lock(mutex_);
        loaded_.wait(lock, [&] { return !unloaded_ || failure_; });
        if (failure_) std::rethrow_exception(failure_);
    }

    // The normal that a draw without normals uses. Only after drain().
    [[nodiscard]] std::array<float, 3> last_normal() const { return last_normal_; }
    void set_last_normal(std::array<float, 3> normal) { last_normal_ = normal; }

    std::uint64_t push(Backend::Work work) {
        std::lock_guard one(producer_);
        std::unique_lock lock(mutex_);
        reserve(lock).work = std::move(work);
        return publish();
    }

    void push(const State& state, const DrawState& draw, CullMode cull,
              std::span<const PrimitiveRange> ranges, std::vector<LoadedVertex>& vertices) {
        ScopedTimer timer(backend_.profile, &Profile::enqueue);
        std::lock_guard one(producer_);
        std::unique_lock lock(mutex_);
        auto& job = reserve(lock);
        lock.unlock();
        job.xf.copy_vertex_state_from(state);
        job.draw = draw;
        job.cull = cull;
        job.ranges.assign(ranges.begin(), ranges.end());
        job.vertices.swap(vertices);
        vertices.clear();
        lock.lock();
        publish();
    }

    // Commands that are not in MEM1 are copied.
    void push(const State& state, const DrawState& draw, CullMode cull, const RawBatch& batch, bool in_mem1) {
        ScopedTimer timer(backend_.profile, &Profile::enqueue);
        std::lock_guard one(producer_);
        std::unique_lock lock(mutex_);
        auto& job = reserve(lock);
        lock.unlock();
        job.xf.copy_vertex_state_from(state);
        job.draw = draw;
        job.cull = cull;
        job.raw = batch;
        if (!in_mem1) {
            job.bytes.assign(batch.commands.begin(), batch.commands.end());
            job.raw.commands = job.bytes;
        }
        lock.lock();
        publish();
    }
};

}  // namespace ezy::gc::gx
