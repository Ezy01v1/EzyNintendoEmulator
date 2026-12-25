#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

// Public header of ezy_jit: it never includes AsmJit and knows no guest CPU.
namespace ezy::jit {

// Read-only view of a threaded renderer's page reservations, for the inline fast path of
// its memory barrier: for the page `paddr >> 12`, an access must wait when the sequence of
// the slot that writes the page (and, for a write, of the slot that reads it) is newer than
// `*completed_seen`, or when `*failed` is set. The owner keeps writing these tables.
struct PageBarrierView {
    const std::uint16_t* writers;   // slot per 4 KiB page
    const std::uint16_t* readers;
    const std::uint64_t* slot_sequence;
    const std::uint64_t* completed_seen;
    const std::atomic<bool>* failed;
};

// The backend reads `failed` as one byte.
static_assert(sizeof(std::atomic<bool>) == 1 && std::atomic<bool>::is_always_lock_free);

// A device port that collects the bytes stored to it, in memory order. Filling it is the
// device's work: Context::fill_gather.
struct GatherBuffer {
    static constexpr std::uint32_t kSize = 32;
    std::uint32_t count = 0;
    std::uint8_t data[kSize]{};
};

// Recent translations of a guest's virtual pages, direct-mapped by page number, for
// IrBuilder::map_address. The owner empties it when a translation may have changed.
struct AddressMapEntry {
    std::uint32_t readable = ~0U, writable = ~0U;  // the virtual page (address >> 12) it is for
    std::uint32_t delta = 0;                       // physical - virtual, modulo 2^32
    std::uint32_t unused = 0;
};
static_assert(sizeof(AddressMapEntry) == 16);
inline constexpr std::uint32_t kAddressMapEntries = 512;

// What every compiled block receives as its only argument. The pointers (guest, ram,
// code_pages) must not change while a block runs: the block may keep them in registers.
struct Context {
    std::uint8_t* guest;                 // base the front-end's guest offsets are relative to
    std::uint8_t* ram;                   // big-endian RAM, physical address 0
    std::uint32_t ram_size;
    const std::uint8_t* code_pages;      // one byte per 4 KiB of ram, nonzero: holds compiled code
    const PageBarrierView* barrier;      // nullptr: no barrier
    const AddressMapEntry* address_map;  // kAddressMapEntries of them; needed by map_address()
    std::int64_t budget;                 // cycles the current block may still use (strict)
    std::int64_t extra_cycles;           // dynamic cycles added by helpers in this block
    void* user;                          // the front-end
    GatherBuffer* gather;                // nullptr: the port cannot be reached now
    std::uint64_t gathered;              // stores native code put there
    std::uint32_t gather_full;           // set to 1 by an exit at a store that would fill it
    // Does the store that fills the port: the low `bytes` of value. Set whenever gather is.
    enum Fill : std::uint32_t { kFilled = 0, kNotFilled = 1, kFilledAndLeave = 2 };
    std::uint32_t (*fill_gather)(Context*, std::uint64_t value, std::uint32_t bytes) noexcept;
    std::uint8_t* scratchpad;            // a second, small RAM; nullptr: it cannot be reached now
    // Where the RAM behind another address is, for `bytes` there, or nullptr: for a checked access
    // out of the other reaches. For a store it has done what a store must (marks, code).
    std::uint8_t* (*far_ram)(Context*, std::uint32_t paddr, std::uint32_t bytes, std::uint32_t store) noexcept;
    // The slow path the backend calls; noexcept, set by the front-end. No C++ exception may
    // cross a native frame. (A barrier's slow path is an exit, not a call: IrBuilder::barrier.)
    std::uint32_t (*code_write)(Context*, std::uint32_t paddr, std::uint32_t bytes) noexcept;  // 1 = compiled code changed
};

enum class ContextField : std::uint8_t { Budget, ExtraCycles };

// Byte offset of a field the IR can read and write.
[[nodiscard]] constexpr std::size_t context_offset(ContextField field) {
    return field == ContextField::Budget ? offsetof(Context, budget) : offsetof(Context, extra_cycles);
}

}  // namespace ezy::jit
