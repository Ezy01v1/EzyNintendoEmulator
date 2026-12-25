#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>

namespace ezy::n64 {

class RspSimd;

// The RSP's recompiler: straight pieces of IMEM, up to a branch and its delay slot, as x86-64 code
// that runs whole. What it leaves to the interpreter ends a block before itself: COP0 (its
// registers, the only way out of the RSP), BREAK and the reserved instructions. So nothing
// outside the RSP can change, or be seen, in the middle of a block.
class RspJit {
public:
    struct Stats {
        std::uint64_t compiled_blocks = 0, native_instructions = 0, fallback_instructions = 0;
        std::uint64_t compile_ns = 0, invalidations = 0;
        std::uint64_t reused_blocks = 0, cache_flushes = 0;
    };
    struct Block {
        // Runs its instructions and returns the next PC. Register 0 must hold 0, and still does.
        using Function = std::uint32_t (*)(std::uint32_t* gpr, std::uint8_t* dmem, RspSimd* vector);
        Function function = nullptr;
        std::uint32_t instructions = 0;
        bool repeatable = false;  // it writes no memory and no vector register
    };

    explicit RspJit(bool deny_execution = false, std::size_t code_budget = 16 * 1024 * 1024);
    ~RspJit();
    RspJit(const RspJit&) = delete;
    RspJit& operator=(const RspJit&) = delete;
    [[nodiscard]] bool available() const;
    // The block at a PC, compiled now if it is new; its function is null if the instruction there
    // is the interpreter's. Valid until the next find() or invalidate().
    [[nodiscard]] const Block& find(std::uint32_t pc, std::span<const std::uint8_t, 4096> imem) {
        const Block* known = entries_[(pc >> 2) & 1023];
        return known != nullptr ? *known : look_up(pc, imem);
    }
    void invalidate();  // IMEM changed
    void ran(std::uint32_t instructions);
    void record_fallback();
    [[nodiscard]] Stats stats() const;

private:
    [[nodiscard]] const Block& look_up(std::uint32_t pc, std::span<const std::uint8_t, 4096> imem);

    struct Impl;
    std::unique_ptr<Impl> impl_;
    // The block at each PC, once found in this IMEM; into the Impl's, valid until it drops them.
    std::array<const Block*, 1024> entries_{};
};

}  // namespace ezy::n64
