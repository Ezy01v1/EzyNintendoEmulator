#pragma once

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <memory>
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
// producer and, only for vertices and only until wait_loaded(), by the preparers. Whoever calls
// that prepares batches too, instead of sleeping.
//
// Games send thousands of tiny batches a frame with nothing changed in between. Those share one
// copy of the state, and one that comes before a preparer has taken the previous joins it.
class DrawQueue {
    // What the drawer needs of a prepared batch.
    struct Prepared {
        std::vector<std::uint8_t> vertices;  // pack_vertices()
        std::vector<std::uint32_t> indices;
    };
    struct Job {
        Backend::Work work;  // if set, all there is to do
        std::shared_ptr<const State> xf;
        std::shared_ptr<const DrawState> draw;
        CullMode cull{};
        std::vector<RawBatch> raw;        // for a preparer, if there are any
        std::size_t raw_bytes = 0;
        std::vector<std::uint8_t> bytes;  // the commands of the only one, unless they are in MEM1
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
    // The first raw job no preparer has, or pushed_. Never one that is not raw: those are done
    // without the preparers, and their slot can hold a later job by the time one looks at it.
    std::uint64_t next_raw_ = 0;
    void skip_to_raw() {
        while (next_raw_ != pushed_ && jobs_[next_raw_ % kJobs].raw.empty()) ++next_raw_;
    }
    std::size_t unloaded_ = 0;                    // raw batches that may still be read from MEM1
    bool stopping_ = false;
    std::exception_ptr failure_;
    std::span<const std::uint8_t> mem1_;
    Omissions* omissions_;
    std::vector<Prepared> spare_;  // used last, taken first: still in the cache
    // The producer's: the latest copy of the state, and others to write over once unused.
    std::vector<std::shared_ptr<State>> snapshots_;
    std::shared_ptr<State> snapshot_;
    std::uint64_t snapshot_version_ = 0;
    std::size_t next_snapshot_ = 0;
    std::thread drawer_;
    std::vector<std::thread> preparers_;

    // What preparing a batch needs and can be kept for the next.
    struct Scratch {
        std::vector<PrimitiveRange> ranges;
        std::vector<LoadedVertex> vertices;
        std::vector<ClipVertex> clip;
    };

    void prepare() {
        Scratch scratch;
        std::unique_lock lock(mutex_);
        for (;;) {
            raw_.wait(lock, [&] { return next_raw_ != pushed_ || stopping_ || failure_; });
            if (next_raw_ == pushed_ || failure_) return;
            if (!prepare_next(lock, scratch)) return;
        }
    }

    // Prepares the next raw batch, which there is. Locked before and after. False if it failed.
    bool prepare_next(std::unique_lock<std::mutex>& lock, Scratch& scratch) {
        auto& [ranges, vertices, clip] = scratch;
        auto& job = jobs_[next_raw_++ % kJobs];
        skip_to_raw();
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
                for (const auto& batch : job.raw) {
                    const auto first_range = ranges.size(), first_vertex = vertices.size();
                    try {
                        load_batch(batch, *job.xf, mem1_, ranges, vertices);
                    } catch (const GxError& e) {  // the others do not depend on it
                        if (!omissions_ || !omissions_->add(e.detail)) throw;
                        ranges.resize(first_range);
                        vertices.resize(first_vertex);
                    }
                }
            }
            lock.lock();
            if (!--unloaded_) loaded_.notify_all();
            loaded = true;
            lock.unlock();
            {
                ScopedTimer timer(backend_.profile, &Profile::transform);
                clip = transform(*job.xf, vertices, std::move(clip));
                stretch_depth(*job.draw, clip);
            }
            ScopedTimer timer(backend_.profile, &Profile::assemble);
            const auto cull = widen(job.draw->lines, ranges, clip) ? CullMode::None : job.cull;
            job.prepared.indices = assemble_indices(ranges, clip, cull, std::move(job.prepared.indices));
            if (!job.prepared.indices.empty()) pack_vertices(clip, job.draw->pixel.texgens, job.prepared.vertices);
        } catch (const GxError& e) {
            if (!omissions_ || !omissions_->add(e.detail)) {
                lock.lock();
                fail();
                return false;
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
            return false;
        }
        lock.lock();
        job.ready = true;
        if (&job == &jobs_[head_]) work_.notify_one();
        return true;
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
            const bool raw = !job.raw.empty();
            lock.unlock();
            try {
                if (job.work) {
                    std::exchange(job.work, {})();
                } else if (raw) {
                    if (!job.prepared.indices.empty()) {
                        ScopedTimer timer(backend_.profile, &Profile::draw);
                        backend_.draw_packed(*job.draw, job.prepared.vertices, job.prepared.indices);
                    }
                } else {
                    {
                        ScopedTimer timer(backend_.profile, &Profile::transform);
                        clip = transform(*job.xf, job.vertices, std::move(clip));
                        stretch_depth(*job.draw, clip);
                    }
                    {
                        ScopedTimer timer(backend_.profile, &Profile::assemble);
                        const auto cull = widen(job.draw->lines, job.ranges, clip) ? CullMode::None : job.cull;
                        triangles = assemble_indices(job.ranges, clip, cull, std::move(triangles));
                    }
                    if (!triangles.empty()) {
                        ScopedTimer timer(backend_.profile, &Profile::draw);
                        backend_.draw_indexed(*job.draw, clip, triangles);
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
            // Not while locked, nor kept until the slot is used again.
            job.xf.reset();
            job.draw.reset();
            lock.lock();
            if (raw) {
                job.raw.clear();
                job.raw_bytes = 0;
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
        job.ready = job.raw.empty();
        tail_ = (tail_ + 1) % kJobs;
        ++count_;
        ++pushed_;
        skip_to_raw();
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

    // Whether wait() would return at once.
    [[nodiscard]] bool finished(std::uint64_t number) {
        std::lock_guard lock(mutex_);
        return pushed_ - count_ >= number || failure_;
    }

    // Until every raw batch so far has been read from MEM1.
    void wait_loaded() {
        ScopedTimer timer(backend_.profile, &Profile::drain);
        std::unique_lock lock(mutex_);
        // Games send most of a frame at its end, and then this is all that goes on: help. Another
        // thread for it would only be in the way of the Gekko's the rest of the time.
        static thread_local Scratch scratch;
        while (unloaded_ && next_raw_ != pushed_ && !failure_) prepare_next(lock, scratch);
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
        std::lock_guard one(producer_);
        fill(state, std::make_shared<const DrawState>(draw), cull, [&](Job& job) {
            job.ranges.assign(ranges.begin(), ranges.end());
            job.vertices.swap(vertices);
            vertices.clear();
        });
    }

    // Commands that are not in MEM1 are copied. The state's last normal is the one before them.
    // The same `draw` object says that the draw state is the same.
    void push(const State& state, const std::shared_ptr<const DrawState>& draw, CullMode cull, const RawBatch& batch,
              bool in_mem1) {
        std::lock_guard one(producer_);
        if (in_mem1 && join(state, draw, cull, batch)) return;
        fill(state, draw, cull, [&](Job& job) {
            job.raw.push_back(batch);
            job.raw_bytes = batch.commands.size();
            if (in_mem1) return;
            job.bytes.assign(batch.commands.begin(), batch.commands.end());
            job.raw.back().commands = job.bytes;
        });
    }

private:
    // Whether snapshot_ is the state for these vertices. The last normal is only for those
    // without one.
    [[nodiscard]] bool current(const State& state) const {
        return snapshot_ && snapshot_version_ == state.version() &&
               (loads_normals(state) || snapshot_->last_normal() == state.last_normal());
    }
    const std::shared_ptr<State>& snapshot(const State& state) {
        if (current(state)) return snapshot_;
        snapshot_.reset();
        std::shared_ptr<State>* free = nullptr;
        if (!snapshots_.empty()) {
            auto& oldest = snapshots_[next_snapshot_ % snapshots_.size()];
            if (oldest.use_count() == 1) free = &oldest, ++next_snapshot_;
        }
        if (!free) free = &snapshots_.emplace_back(std::make_shared<State>());
        // Pairs with the release of the last consumer that dropped it.
        std::atomic_thread_fence(std::memory_order_acquire);
        (*free)->copy_vertex_state_from(state);
        snapshot_ = *free;
        snapshot_version_ = state.version();
        return snapshot_;
    }

    // Adds the batch to the last job if that is the same but for the vertices and no preparer
    // has it yet. Lines have to be alone.
    bool join(const State& state, const std::shared_ptr<const DrawState>& draw, CullMode cull, const RawBatch& batch) {
        constexpr std::size_t kMostBatches = 128, kMostBytes = 32 * 1024;
        const auto lines = [](const RawBatch& b) { return (b.commands[0] & 0x78) >> 3 >= static_cast<int>(Primitive::Lines); };
        if (!current(state) || lines(batch)) return false;
        std::lock_guard lock(mutex_);
        if (!count_ || next_raw_ >= pushed_ || failure_) return false;
        auto& job = jobs_[(pushed_ - 1) % kJobs];
        if (job.raw.empty() || !job.bytes.empty() || job.xf != snapshot_ || job.draw != draw || job.cull != cull ||
            job.raw.size() >= kMostBatches || job.raw_bytes + batch.commands.size() > kMostBytes || lines(job.raw.front()))
            return false;
        job.raw.push_back(batch);
        job.raw_bytes += batch.commands.size();
        return true;
    }

    template <typename Rest>
    void fill(const State& state, std::shared_ptr<const DrawState> draw, CullMode cull, Rest rest) {
        ScopedTimer timer(backend_.profile, &Profile::enqueue);
        const auto& xf = snapshot(state);
        std::unique_lock lock(mutex_);
        auto& job = reserve(lock);
        lock.unlock();
        job.xf = xf;
        job.draw = std::move(draw);
        job.bytes.clear();
        job.cull = cull;
        rest(job);
        lock.lock();
        publish();
    }
};

}  // namespace ezy::gc::gx
