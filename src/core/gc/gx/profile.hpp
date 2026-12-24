#pragma once

#include <chrono>
#include <cstdint>

namespace ezy::gc::gx {

// Inclusive wall times. A map can include driver synchronization and CPU scheduling.
struct Profile {
    struct Sample {
        std::uint64_t calls = 0;
        std::uint64_t ns = 0;
    };
    bool enabled = false;
    Sample run_cp;
    Sample load_vertices;
    Sample enqueue;
    Sample drain;
    // In threaded mode only the worker updates transform, assemble, draw and
    // the backend draw timers. The producer reads them after drain().
    Sample transform;
    Sample assemble;
    Sample draw_state;
    Sample textures;
    Sample draw;
    Sample submit;
    Sample vertex_map;
    Sample efb_copy;
    Sample efb_map;
    Sample xfb_map;
    Sample shader;          // first uses of a pixel shader (the drawing thread)
    Sample shader_compile;  // of those, the ones that had to be compiled
    Sample new_texture;  // textures decoded and created after a cache miss
    Sample copy_map;  // reads of deferred copies, wherever the access came from
};

class ScopedTimer {
    using Clock = std::chrono::steady_clock;
    Profile::Sample* sample_;
    Clock::time_point start_;

public:
    ScopedTimer(Profile& profile, Profile::Sample Profile::*stage)
        : sample_(profile.enabled ? &(profile.*stage) : nullptr), start_(sample_ ? Clock::now() : Clock::time_point{}) {}
    ScopedTimer(const ScopedTimer&) = delete;
    ScopedTimer& operator=(const ScopedTimer&) = delete;
    ~ScopedTimer() {
        if (!sample_) return;
        ++sample_->calls;
        sample_->ns += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start_).count();
    }
};

}  // namespace ezy::gc::gx
