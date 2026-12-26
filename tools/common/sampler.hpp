#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace ezy {

// A sampling profiler for the runners (Windows x64; start() fails elsewhere): every millisecond,
// where the calling thread is, or every thread the process has when it starts. Suspends them
// for an instant each time, so the timings of a profiled run are only a diagnosis.
class Sampler {
public:
    Sampler();
    ~Sampler();
    bool start(bool all_threads);
    void stop();
    // Function,File,Samples,Percent as CSV; with all the threads, a column before them with the
    // thread (0 is the one that called start) and the percentages of each. `native`: the name
    // of what runs outside any module, a JIT's code.
    bool write(const std::string& path, const std::string& native) {
        return write(path, [&](std::uintptr_t) { return native; });
    }
    bool write(const std::string& path, const std::function<std::string(std::uintptr_t)>& native);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ezy
