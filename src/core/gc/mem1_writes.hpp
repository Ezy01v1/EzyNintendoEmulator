#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "jit/code_pages.hpp"

namespace ezy::gc {

// The CPU thread owns all MEM1 writes, and every writer calls note() for its range before native
// code runs again: that drops the translations of the instructions in it.
struct Mem1Writes {
    static constexpr auto shift = jit::CodePages::kPageShift;
    static constexpr unsigned line_shift = 5;
    std::uint64_t* generations = nullptr;  // per page, incremented by each write
    std::uint8_t* code_lines = nullptr;    // per 32 bytes, nonzero if any was compiled
    void (*code_written)(void* owner, std::size_t at, std::size_t bytes) noexcept = nullptr;
    void* owner = nullptr;

    // Call only for a range already checked against the backing MEM1 span.
    void note(std::size_t at, std::size_t bytes) const noexcept {
        if (!generations || !bytes) return;
        const auto last = (at + bytes - 1) >> shift;
        for (auto page = at >> shift; page <= last; ++page) ++generations[page];
        if (!code_lines) return;
        const auto line = at >> line_shift, lines = ((at + bytes - 1) >> line_shift) - line + 1;
        if (lines == 1 ? code_lines[line] != 0
                       : std::any_of(code_lines + line, code_lines + line + lines, [](auto mark) { return mark != 0; }))
            code_written(owner, at, bytes);
    }
    // Generations only grow, so an equal sum means that nothing in the range was written.
    std::uint64_t sum(std::size_t at, std::size_t bytes) const noexcept {
        std::uint64_t total = 0;
        for (auto page = at >> shift; page <= (at + bytes - 1) >> shift; ++page) total += generations[page];
        return total;
    }
};

}  // namespace ezy::gc
