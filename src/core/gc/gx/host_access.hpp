#pragma once

#include <cstdint>

namespace ezy::gc::gx {

// The memory access of an x86-64 instruction, for a fault handler: how wide it is and, for the
// plain moves that nearly all of the emulator's accesses are, all it takes to do it by hand.
struct HostAccess {
    unsigned bytes = 0;     // 0: not known
    unsigned length = 0;    // of the instruction; 0 if it is not one of those moves
    bool store = false;
    bool big_endian = false;  // MOVBE
    unsigned reg = 0;       // as encoded: rax, rcx, rdx, rbx, rsp, rbp, rsi, rdi, r8...
    unsigned reg_bytes = 0;  // what a load writes; 4 clears the upper half
};
[[nodiscard]] HostAccess decode_host_access(const std::uint8_t* code);

// Does a move: `memory` is where its bytes are, `registers` the sixteen in encoding order.
void run_host_access(const HostAccess& access, std::uint8_t* memory, std::uint64_t* registers);

}  // namespace ezy::gc::gx
