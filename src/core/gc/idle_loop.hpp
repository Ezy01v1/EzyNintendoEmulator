#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

namespace ezy::gc {

// What one trip of a loop did to memory, to tell whether it left everything as it was.
// Memory reports here while it is watched.
class MemoryWatch {
public:
    void begin() {
        writes_.clear();
        devices_ = changed_ = false;
    }
    // Before `bytes` (8 or less) at `at` are written.
    void writing(const std::uint8_t* at, unsigned bytes, const std::uint8_t* now) {
        if (writes_.size() == kMostWrites) devices_ = true;
        if (devices_) return;
        Write w{at, bytes, {}};
        std::memcpy(w.before.data(), at, bytes);
        changed_ = changed_ || std::memcmp(at, now, bytes) != 0;
        writes_.push_back(w);
    }
    // A device was read or written: what it does cannot be repeated or left out.
    void device() { devices_ = true; }
    [[nodiscard]] bool devices() const { return devices_; }
    // Whether all of memory is as it was at begin().
    [[nodiscard]] bool restored() const;

private:
    static constexpr std::size_t kMostWrites = 4096;
    struct Write {
        const std::uint8_t* at;
        unsigned bytes;
        std::array<std::uint8_t, 8> before;
    };
    std::vector<Write> writes_;
    bool devices_ = false;
    bool changed_ = false;  // some write was not of what was there
};

}  // namespace ezy::gc
