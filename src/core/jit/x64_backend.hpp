#pragma once

#include <cstdint>
#include <span>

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

// How one exit of a linked block continues. Static: at `pc`, whose block has a fixed number.
// Dynamic: at the guest address the block has stored at LinkTable::guest_pc.
struct ExitLink {
    enum class Kind : std::uint8_t { None, Static, Dynamic };
    Kind kind = Kind::None;
    std::uint32_t count = 0;   // instructions this exit retires
    std::uint32_t last = 0;    // address of the last one
    std::uint32_t target = 0;  // Static: the number of the next block
    std::uint32_t pc = 0;      // Static: its address
};

// Where linked blocks find each other, as offsets from the Context. A link jumps to whatever
// `targets` has for the next block, with that block's guest address in EAX: its code, or
// `miss` while it has none that is valid. A block first checks that `left` covers all of it and
// that nothing it needs is blocked; otherwise it goes to `miss` itself.
struct LinkTable {
    std::int32_t targets = 0;             // u64 code address per block number
    std::int32_t index = 0;               // u32 block number per RAM word, for dynamic targets
    std::int32_t left = 0, blocked = 0;   // i32 instructions, u32 mask
    std::int32_t last = 0, current = 0;   // u32: the last link's ExitLink::last; the block that left
    std::uint32_t guest_pc = 0;           // guest offset
    std::uint32_t base = 0, limit = 0;    // dynamic targets are in [base, base + limit)
    std::uintptr_t miss = 0;
};

// What stores to RAM update or respect, as offsets from the Context; 0: nothing.
struct WriteMarks {
    std::int32_t generations = 0;  // u64 per 4 KiB page: incremented
    std::int32_t code_lines = 0;   // u8 per 32 bytes: a checked store to a nonzero one takes its slow exit
};

// Translates a verified block to x86-64 code in `buffer`; failures come back as CompileError.
// A nonzero `leave` opts into the linked Windows x64 ABI. The returned address is then a jump
// target only. The caller saves all nonvolatile GPRs, pins context/guest/ram in r15/r14/r13,
// and supplies 32 bytes of shadow space at a 16-byte aligned RSP. An exit without a link stores
// the block's number at LinkTable::current and jumps to `leave` with its tag in EAX.
// When cached_word is present the caller owns R12D for that guest I32 between blocks. It must
// be accessed only by whole-word IR loads/stores, never through helpers or overlapping accesses.
struct BlockAbi {
    WriteMarks marks{};
    std::uintptr_t leave = 0;
    std::uint32_t cached_word = ~0u;
    LinkTable table{};
    std::uint32_t number = 0, pc = 0, words = 0, needs = 0;
    std::span<const ExitLink> links;  // by ExitId; only exits without ops can be linked
};
[[nodiscard]] Compiled compile(const IrBlock& block, CodeBuffer& buffer, const BlockAbi& abi = {});

}  // namespace ezy::jit
