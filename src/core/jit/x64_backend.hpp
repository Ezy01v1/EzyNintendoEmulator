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

// How one exit of a linked block continues. Static: at the block of a fixed slot. Dynamic: at
// the guest address the block has stored at LinkTable::guest_pc.
struct ExitLink {
    enum class Kind : std::uint8_t { None, Static, Dynamic };
    Kind kind = Kind::None;
    std::uint32_t count = 0;       // instructions this exit retires
    std::uint32_t last = 0;        // address of the last one, stored when the link is taken
    std::uint32_t slot = 0;        // Static: byte offset from LinkTable::slots
    std::uint32_t tag = 0;         // Static: the tag the slot must hold
    std::uint32_t generation = 0;  // Static: byte offset from LinkTable::generations
};

// Where a link finds the next block and what it must check, as offsets from the Context. A slot
// has the entry point, a tag, requirements (their high byte is the block's instruction count)
// and the write generation its code was compared at. A link is taken only if the tag matches,
// the page's generation is still that one, no requirement is blocked, and the instructions
// left, after this exit's, cover the whole next block.
struct LinkTable {
    std::int32_t slots = 0, fn = 0, tag = 0, requirements = 0, generation = 0;
    std::int32_t generations = 0;                      // u64 per 4 KiB page
    std::int32_t left = 0, blocked = 0, last = 0, current = 0;
    // Dynamic targets: `index` holds a u32 slot number (slots are 32 bytes) per RAM word.
    std::int32_t index = 0;
    std::uint32_t guest_pc = 0, base = 0, limit = 0;   // guest offset; the addresses [base, base + limit)
    std::uint32_t tag_bits = 0;                        // the tag is physical address | tag_bits
};

// Translates a verified block to x86-64 code in `buffer`; failures come back as CompileError.
// A nonzero `leave` opts into the linked Windows x64 ABI. The returned address is then a jump
// target only. The caller saves all nonvolatile GPRs, pins context/guest/ram in r15/r14/r13,
// and supplies 32 bytes of shadow space at a 16-byte aligned RSP. An exit without a link, or
// whose link is not taken, jumps to `leave` with its tag in EAX.
// When cached_word is present the caller owns R12D for that guest I32 between blocks. It must
// be accessed only by whole-word IR loads/stores, never through helpers or overlapping accesses.
struct LinkedAbi {
    std::uintptr_t leave = 0;
    std::uint32_t cached_word = ~0u;
    // Optional per-page write generations. The table outlives all compiled blocks.
    std::uint64_t* write_generations = nullptr;
    LinkTable table{};
    std::span<const ExitLink> links;  // by ExitId; only exits without ops can be linked
};
[[nodiscard]] Compiled compile(const IrBlock& block, CodeBuffer& buffer, const LinkedAbi& abi = {});

}  // namespace ezy::jit
