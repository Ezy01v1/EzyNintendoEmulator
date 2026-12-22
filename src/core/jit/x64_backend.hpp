#pragma once

#include <cstdint>

#include "jit/code_buffer.hpp"
#include "jit/ir.hpp"

// Public header of ezy_jit: it never includes AsmJit.
namespace ezy::jit {

enum class CompileError : std::uint8_t {
    None,
    OutOfSpace,   // the block does not fit the buffer's remaining budget: reset() and retry
    Unsupported,  // no native code in this build, or the block uses something the backend lacks
};

struct Compiled {
    BlockFn fn = nullptr;
    CompileError error = CompileError::None;
};

// Translates a verified block to x86-64 code in `buffer`; failures come back as CompileError.
// A nonzero continuation opts into the threaded Windows x64 ABI. The returned
// address is then a jump target only. The caller saves all nonvolatile GPRs,
// pins context/guest/ram in r15/r14/r13, and supplies 32 bytes of shadow space
// at a 16-byte aligned RSP. The block jumps back with its exit tag in EAX.
// When cached_word is present the dispatcher owns R12D for that guest I32
// between blocks. It must be accessed only by whole-word IR loads/stores,
// never through helpers or overlapping accesses.
struct ThreadedAbi {
    std::uintptr_t continuation = 0;
    std::uint32_t cached_word = ~0u;
    // Optional per-page write generations. The table outlives all compiled blocks.
    std::uint64_t* write_generations = nullptr;
    // A static terminal exit can jump to a shorter continuation with
    // ECX = expected entry PC, EDX = destination PC, R8 = stable target slot.
    std::uintptr_t direct = 0;
    std::uint32_t source = 0, destination = 0;
    const void* target_slot = nullptr;
};
[[nodiscard]] Compiled compile(const IrBlock& block, CodeBuffer& buffer, ThreadedAbi abi = {});

}  // namespace ezy::jit
