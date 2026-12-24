#pragma once

#include <cstdint>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace ezy::gc {

// What a game asked for that the emulator does not model and was left out, for the machine to go
// on: a draw with an unknown effect is not drawn, an unknown register reads 0. Without one of
// these (tests, checks against the reference) all of that stops the emulation instead. The
// graphics threads report here too.
class Omissions {
public:
    static constexpr std::size_t kMost = 64;  // different ones, listed and printed

    // Always true: for `if (!omissions || !omissions->add(...)) throw;`.
    bool add(const std::string& what) {
        std::lock_guard lock(mutex_);
        if (const auto it = seen_.find(what); it != seen_.end()) {
            ++it->second;
        } else if (seen_.size() < kMost) {
            seen_.emplace(what, 1);
            std::cerr << "GameCube: left out: " << what << '\n';
        }
        return true;
    }
    [[nodiscard]] std::vector<std::pair<std::string, std::uint64_t>> list() const {
        std::lock_guard lock(mutex_);
        return {seen_.begin(), seen_.end()};
    }

private:
    mutable std::mutex mutex_;
    std::map<std::string, std::uint64_t> seen_;
};

}  // namespace ezy::gc
