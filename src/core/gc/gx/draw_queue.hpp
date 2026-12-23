#pragma once

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <mutex>
#include <span>
#include <thread>
#include <utility>
#include <vector>

#include "gc/gx/draw_state.hpp"
#include "gc/gx/primitives.hpp"
#include "gc/gx/transform.hpp"
#include "gc/gx/vertex_loader.hpp"
#include "gc/omissions.hpp"

namespace ezy::gc::gx {

// Draws and the backend's own work, done in the order they are pushed by one thread, the drawer.
// Producers are the CP and, for the backend's work, the Gekko.
//
// A raw batch goes through a preparer first: any of a few threads, each with a batch of its own,
// decodes its vertices, does XF and assembles the triangles. Guest memory is read by the
// producer and, only for vertices and only until wait_loaded(), by the preparers.
class DrawQueue {
    // What the drawer needs of a prepared batch.
    struct Prepared {
        std::vector<std::uint8_t> vertices;  // pack_vertices()
        std::vector<std::uint32_t> indices;
    };
    struct Job {
        Backend::Work work;  // if set, all there is to do
        State xf;
        DrawState draw;
        CullMode cull{};
        RawBatch raw;  // for a preparer, if it has commands
        std::vector<std::uint8_t> bytes;  // they, unless they are in MEM1
        bool ready = false;               // for the drawer
        Prepared prepared;
        // Decoded by the producer instead.
        std::vector<PrimitiveRange> ranges;
        std::vector<LoadedVertex> vertices;
    };
    static constexpr auto kNone = ~std::uint64_t{0};

    Backend& backend_;
    std::vector<Job> jobs_ = std::vector<Job>(kJobs);
    std::mutex mutex_;
    std::mutex producer_;  // of a whole push()
    std::condition_variable work_, space_, done_, raw_, loaded_;
    std::size_t head_ = 0, tail_ = 0, count_ = 0;
    std::uint64_t pushed_ = 0, awaited_ = kNone;  // jobs, numbered from 1; the first a wait() is for
    std::uint64_t next_raw_ = 0;                  // jobs the preparers have been past
    std::size_t unloaded_ = 0;                    // raw batches that may still be read from MEM1
    bool stopping_ = false;
    std::exception_ptr failure_;
    std::span<const std::uint8_t> mem1_;
    Omissions* omissions_;
    std::vector<Prepared> spare_;  // used last, taken first: still in the cache
    std::thread drawer_;
    std::vector<std::thread> preparers_;

    void prepare() {
        std::vector<PrimitiveRange> ranges;
        std::vector<LoadedVertex> vertices;
        std::vector<ClipVertex> clip;
        std::unique_lock lock(mutex_);
        for (;;) {
            raw_.wait(lock, [&] {
                while (next_raw_ != pushed_ && jobs_[next_raw_ % kJobs].raw.commands.empty()) ++next_raw_;
                return next_raw_ != pushed_ || stopping_ || failure_;
            });
            if (next_raw_ == pushed_ || failure_) return;
            auto& job = jobs_[next_raw_++ % kJobs];
            if (!spare_.empty()) {
                job.prepared = std::move(spare_.back());
                spare_.pop_back();
            }
            lock.unlock();
            bool loaded = false;
            try {
                ranges.clear();
                vertices.clear();
                {
                    ScopedTimer timer(backend_.profile, &Profile::load_vertices);
                    load_batch(job.raw, job.xf, mem1_, ranges, vertices);
                }
                lock.lock();
                if (!--unloaded_) loaded_.notify_all();
                loaded = true;
                lock.unlock();
                {
                    ScopedTimer timer(backend_.profile, &Profile::transform);
                    clip = transform(job.xf, vertices, std::move(clip));
                    stretch_depth(job.draw, clip);
                }
                ScopedTimer timer(backend_.profile, &Profile::assemble);
                const auto cull = widen(job.draw.lines, ranges, clip) ? CullMode::None : job.cull;
                job.prepared.indices = assemble_indices(ranges, clip, cull, std::move(job.prepared.indices));
                if (!job.prepared.indices.empty()) pack_vertices(clip, job.draw.pixel.texgens, job.prepared.vertices);
            } catch (const GxError& e) {
                if (!omissions_ || !omissions_->add(e.detail)) {
                    lock.lock();
                    fail();
                    return;
                }
                job.prepared.indices.clear();
                if (!loaded) {
                    lock.lock();
                    if (!--unloaded_) loaded_.notify_all();
                    lock.unlock();
                }
            } catch (...) {
                if (!lock.owns_lock()) lock.lock();
                fail();
                return;
            }
            lock.lock();
            job.ready = true;
            if (&job == &jobs_[head_]) work_.notify_one();
        }
    }

    // On a consumer, locked, in a handler.
    void fail() {
        if (!failure_) failure_ = std::current_exception();
        space_.notify_one();
        done_.notify_all();
        loaded_.notify_all();
        raw_.notify_all();
        work_.notify_one();
    }

    void draw() {
        std::vector<ClipVertex> clip;
        std::vector<std::uint32_t> triangles;
        std::unique_lock lock(mutex_);
        for (;;) {
            work_.wait(lock, [&] { return (count_ && jobs_[head_].ready) || (stopping_ && !count_) || failure_; });
            if (!count_ || failure_) return;
            auto& job = jobs_[head_];
            const bool raw = !job.raw.commands.empty();
            lock.unlock();
            try {
                if (job.work) {
                    std::exchange(job.work, {})();
                } else if (raw) {
                    if (!job.prepared.indices.empty()) {
                        ScopedTimer timer(backend_.profile, &Profile::draw);
                        backend_.draw_packed(job.draw, job.prepared.vertices, job.prepared.indices);
                    }
                } else {
                    {
                        ScopedTimer timer(backend_.profile, &Profile::transform);
                        clip = transform(job.xf, job.vertices, std::move(clip));
                        stretch_depth(job.draw, clip);
                    }
                    {
                        ScopedTimer timer(backend_.profile, &Profile::assemble);
                        const auto cull = widen(job.draw.lines, job.ranges, clip) ? CullMode::None : job.cull;
                        triangles = assemble_indices(job.ranges, clip, cull, std::move(triangles));
                    }
                    if (!triangles.empty()) {
                        ScopedTimer timer(backend_.profile, &Profile::draw);
                        backend_.draw_indexed(job.draw, clip, triangles);
                    }
                }
            } catch (const GxError& e) {
                if (!omissions_ || !omissions_->add(e.detail)) {
                    lock.lock();
                    fail();
                    return;
                }
            } catch (...) {
                lock.lock();
                fail();
                return;
            }
            lock.lock();
            if (raw) {
                job.raw = {};
                spare_.push_back(std::move(job.prepared));
            }
            head_ = (head_ + 1) % kJobs;
            --count_;
            if (count_ + 1 == kJobs) space_.notify_one();
            if (pushed_ - count_ >= awaited_) {
                awaited_ = kNone;  // who still waits says so again
                done_.notify_all();
            }
        }
    }

    // The slot to fill. Unpublished until publish(), so filling it can overlap the consumers.
    Job& reserve(std::unique_lock<std::mutex>& lock) {
        space_.wait(lock, [&] { return count_ < kJobs || failure_; });
        if (failure_) std::rethrow_exception(failure_);
        return jobs_[tail_];
    }
    std::uint64_t publish() {
        if (failure_) std::rethrow_exception(failure_);
        auto& job = jobs_[tail_];
        job.ready = job.raw.commands.empty();
        tail_ = (tail_ + 1) % kJobs;
        ++count_;
        ++pushed_;
        if (!job.ready) {
            ++unloaded_;
            raw_.notify_one();
        } else if (count_ == 1) {
            work_.notify_one();
        }
        return pushed_;
    }

public:
    // A frame arrives in bursts, and the drawer catches up while the game computes the next one.
    static constexpr std::size_t kJobs = 512;

    // With `mem1`, a view of it for other threads, push() also takes raw batches.
    explicit DrawQueue(Backend& backend, std::span<const std::uint8_t> mem1 = {}, unsigned preparers = 2,
                       Omissions* omissions = nullptr)
        : backend_(backend), mem1_(mem1), omissions_(omissions), drawer_([this] { draw(); }) {
        for (unsigned i = 0; !mem1.empty() && i < preparers; ++i) preparers_.emplace_back([this] { prepare(); });
    }
    ~DrawQueue() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        work_.notify_one();
        raw_.notify_all();
        for (auto& thread : preparers_) thread.join();
        drawer_.join();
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

    std::uint64_t push(Backend::Work work) {
        std::lock_guard one(producer_);
        std::unique_lock lock(mutex_);
        reserve(lock).work = std::move(work);
        return publish();
    }

    void push(const State& state, const DrawState& draw, CullMode cull,
              std::span<const PrimitiveRange> ranges, std::vector<LoadedVertex>& vertices) {
        fill(state, draw, cull, [&](Job& job) {
            job.ranges.assign(ranges.begin(), ranges.end());
            job.vertices.swap(vertices);
            vertices.clear();
        });
    }

    // Commands that are not in MEM1 are copied. The state's last normal is the one before them.
    void push(const State& state, const DrawState& draw, CullMode cull, const RawBatch& batch, bool in_mem1) {
        fill(state, draw, cull, [&](Job& job) {
            job.raw = batch;
            if (in_mem1) return;
            job.bytes.assign(batch.commands.begin(), batch.commands.end());
            job.raw.commands = job.bytes;
        });
    }

private:
    template <typename Rest>
    void fill(const State& state, const DrawState& draw, CullMode cull, Rest rest) {
        ScopedTimer timer(backend_.profile, &Profile::enqueue);
        std::lock_guard one(producer_);
        std::unique_lock lock(mutex_);
        auto& job = reserve(lock);
        lock.unlock();
        job.xf.copy_vertex_state_from(state);
        job.draw = draw;
        job.cull = cull;
        rest(job);
        lock.lock();
        publish();
    }
};

}  // namespace ezy::gc::gx
