#pragma once

#include <cstddef>
#include <cstdint>

#include "jit/code_pages.hpp"

namespace ezy::gc {

// The CPU thread owns all MEM1 writes. A compiled block fits in one page.
// An updated generation makes every cached entry on that page require a
// byte comparison before reuse, including the targets of native links.
struct Mem1Writes {
    static constexpr auto shift = jit::CodePages::kPageShift;
    std::uint64_t* generations = nullptr;

    // Call only for a range already checked against the backing MEM1 span.
    void note(std::size_t at, std::size_t bytes) const noexcept {
        if (!generations || !bytes) return;
        const auto last = (at + bytes - 1) >> shift;
        for (auto page = at >> shift; page <= last; ++page) ++generations[page];
    }
};

}  // namespace ezy::gc
