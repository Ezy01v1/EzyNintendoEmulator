#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ezy::gc {

// Zeroed memory seen at two host addresses where the system allows it. Page protection on the
// first (gx::DeferredCopies) does not reach the second, which other threads read without
// faulting. What the first view would only show after a fault is not there yet in the second.
class GuestRam {
public:
    explicit GuestRam(std::size_t bytes);
    ~GuestRam();
    GuestRam(const GuestRam&) = delete;
    GuestRam& operator=(const GuestRam&) = delete;

    [[nodiscard]] std::uint8_t* data() { return bytes_.data(); }
    [[nodiscard]] std::span<std::uint8_t> bytes() { return bytes_; }
    [[nodiscard]] std::span<const std::uint8_t> bytes() const { return bytes_; }
    // Empty if there is no second view.
    [[nodiscard]] std::span<const std::uint8_t> alias() const { return alias_; }

private:
    std::span<std::uint8_t> bytes_;
    std::span<const std::uint8_t> alias_;
    std::vector<std::uint8_t> heap_;  // without the views
};

}  // namespace ezy::gc
