#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>

#include "jit/block_cache.hpp"
#include "jit/context.hpp"
#include "n64/cpu/cpu_bus.hpp"
#include "n64/cpu/vr4300.hpp"
#include "n64/cpu/vr4300_decode.hpp"

namespace ezy::n64 {

// How a block treats an instruction (vr4300_jit_decode.cpp):
//   Native      translated to IR: the integer ALU (vr4300_jit_alu.cpp), the 64-bit ops
//               only when allow_64bit (else InPlace: the interpreter raises RI); every
//               branch (vr4300_jit_branch.cpp); most of COP1 (vr4300_jit_fpu.cpp); LB LBU
//               LH LHU LW SB SH SW LWC1 LDC1 SWC1 SDC1, and LWU LD SD only when allow_64bit
//               (vr4300_jit_memory.cpp), which leave the block before themselves unless
//               they are aligned cached accesses inside direct RAM that the threaded RDP's
//               barrier lets through
//   InPlace     Vr4300::execute_in_place, called from the block
//   Memory      any other load or store (LWL..SDR, LL/SC, the 64-bit ones without
//               allow_64bit): Vr4300::execute_memory_in_place, which exits before it
//               unless it is a kernel-mode kseg0/kseg1 access inside direct RAM
//   OutOfBlock  COP0: the block ends before it and Vr4300::step() runs it
enum class Kind : std::uint8_t { Native, InPlace, Memory, OutOfBlock };
[[nodiscard]] Kind classify(std::uint32_t instr, bool allow_64bit);
// J JAL JR JALR, B*, B*L, the REGIMM branches (and their -AL forms), BC1*.
[[nodiscard]] bool is_branch(std::uint32_t instr);
// The static cycles of an integer ALU instruction under this mode (1; MULT/MULTU 6;
// DMULT/DMULTU 9), 0 if it is not one (vr4300_jit_alu.cpp). Native branches take 1.
[[nodiscard]] std::uint32_t alu_cycles(std::uint32_t instr, bool allow_64bit);
// The static cycles of a COP1 instruction that runs natively, 0 if it is not one or is one of
// its branches, loads and stores (vr4300_jit_fpu.cpp).
[[nodiscard]] std::uint32_t fpu_cycles(std::uint32_t instr, bool allow_64bit);
// Whether a load or store runs natively under this mode (vr4300_jit_memory.cpp).
[[nodiscard]] bool is_native_memory(std::uint32_t instr, bool allow_64bit);

inline constexpr unsigned kMaxBlockInstructions = 64;

// Byte offsets of Vr4300 members from Context::guest (= &cpu), for native code.
struct GuestOffsets {
    std::uint32_t gpr = 0, hi = 0, lo = 0, pc = 0, next_pc = 0, in_delay_slot = 0, branch_taken = 0,
                  idle_candidate = 0, status = 0, fpr = 0, fcr31 = 0;
    std::uint64_t fpu = 0;  // the Cop1's host address, for its functions
};

// The VR4300 CPU JIT: compiles blocks of kernel-mode code from direct RAM and runs them in
// place of Vr4300::step(), with the same result instruction for instruction. The code is in
// kseg0 or, in kuseg, wherever the TLB maps it (GoldenEye 007 pages its code in from the
// cartridge); a page the TLB misses is left to the interpreter, which raises the exception.
// A block ends after a branch and its delay slot, before an OutOfBlock instruction, at
// kMaxBlockInstructions, or at the end of its 4 KiB page or of direct RAM. A delay slot
// is native or in place like any other instruction.
class Vr4300Jit {
public:
    // Registers itself as the bus's code watch (CpuBus::set_code_watch) until destroyed.
    // code_budget caps the executable memory, allocated as blocks need it; reaching it
    // flushes every block. With native loads and stores, MK64's first 1900 fields compile
    // about 68 MB of code: under the former 32 MiB, flushes and recompiles halved the speed.
    Vr4300Jit(Vr4300& cpu, CpuBus& bus, std::size_t code_budget = std::size_t{128} * 1024 * 1024);
    ~Vr4300Jit();
    Vr4300Jit(const Vr4300Jit&) = delete;
    Vr4300Jit& operator=(const Vr4300Jit&) = delete;

    // False when this build has no native code: execute() then never runs anything.
    [[nodiscard]] bool available() const { return available_; }

    struct Result {
        std::uint64_t cycles = 0, instructions = 0;
    };
    // Runs blocks from cpu.pc() while each fits strictly below min(event_budget,
    // cycles_until_compare()). Retires Count/Random (retire_many) itself.
    // instructions == 0: the caller runs cpu.step(). Throws std::runtime_error in check
    // mode when a block no longer matches RAM, before running it.
    // It also stops after the block that reaches `soft_budget`.
    Result execute(std::uint64_t event_budget, std::uint64_t soft_budget = ~std::uint64_t{0});
    // Drops the blocks over [begin, end). The bus's code watch calls it for every write
    // over compiled code (CpuBus::note_ram_write), stores run in place included: a block
    // whose own store drops code leaves right after it (CodeChanged). Native stores call
    // native_code_write instead, through the same table, with the same effect.
    void invalidate_ram(std::uint32_t begin, std::uint32_t end);
    void flush();
    // Debugging: before entering each block, compare the words it was compiled from with
    // RAM; a difference means some writer did not report its write.
    void set_check(bool enabled) { check_ = enabled; }

    // in_place and native: instructions retired by blocks, through a helper or as native
    // code. exits_before: blocks left before an instruction the interpreter must run.
    struct Stats {
        std::uint64_t compiled = 0, in_place = 0, native = 0, out_of_block = 0, exits_before = 0, compile_ns = 0,
                      invalidations = 0, flushes = 0, resume_skips = 0, compile_max_ns = 0, code_bytes = 0;
    };
    [[nodiscard]] Stats stats() const;

private:
    // What a helper tells its block (the value Helper returns).
    enum Status : std::uint64_t { kOk, kAfter, kBefore };
    // Helper flags (second argument).
    static constexpr std::uint64_t kFlagMemory = 1;

    // The Helper every block calls: runs one instruction in place; block_cycles is the
    // block's static cycle count, for the budget check.
    static std::uint64_t run_instruction(jit::Context* ctx, std::uint64_t instr, std::uint64_t flags,
                                         std::uint64_t block_cycles) noexcept;
    std::uint64_t run(std::uint32_t instr, std::uint64_t flags, std::uint64_t block_cycles);
    static void on_code_write(void* self, std::uint32_t begin, std::uint32_t end);
    // Context::code_write: a native store over a marked page; 1 if it dropped a block, or if it
    // caught an error (the store is retired; execute() rethrows the error at the boundary).
    static std::uint32_t native_code_write(jit::Context* ctx, std::uint32_t paddr, std::uint32_t bytes) noexcept;
    void verify(const jit::Block& block) const;
    [[nodiscard]] std::uint32_t mode_key() const;
    // Where the code at `pc` is in direct RAM, and its block key (`mode`, plus the virtual page
    // when mapped: the block's branches and links depend on it). False: the interpreter's.
    [[nodiscard]] bool locate(std::uint64_t pc, std::uint32_t mode, std::uint32_t& paddr, std::uint32_t& key);
    [[nodiscard]] bool kernel_mode() const;
    const jit::Block* compile(std::uint32_t paddr, std::uint32_t key);
    void retire(std::uint64_t cycles, std::uint64_t instructions, std::uint64_t until_compare);

    Vr4300& cpu_;
    CpuBus& bus_;
    jit::BlockCache cache_;
    jit::Context ctx_{};
    jit::PageBarrierView barrier_view_{};  // ctx_.barrier while the bus has one (execute())
    GuestOffsets offsets_;
    // Recent translations of mapped code, by virtual page; valid for one TLB version and ASID.
    struct MappedPage {
        std::uint32_t virtual_page = ~0U, physical_page = 0;
    };
    std::array<MappedPage, 64> mapped_{};
    std::uint32_t mapped_version_ = 0;
    std::uint8_t mapped_asid_ = 0;
    // The blocks last run, by PC: most jumps go where one went a moment ago. An entry of an older
    // generation is empty: blocks dropped or replaced, another mode, TLB contents or ASID.
    struct Recent {
        std::uint64_t pc = 0;
        const jit::Block* block = nullptr;
        std::uint64_t generation = 0;
    };
    std::array<Recent, 4096> recent_{};
    std::uint64_t generation_ = 1;
    std::uint32_t recent_mode_ = 0;
    bool available_ = false;
    bool check_ = false;
    bool code_changed_ = false;  // invalidate_ram() dropped a block since run() cleared it
    std::exception_ptr error_;  // a C++ exception a helper caught, rethrown by execute()
    Stats stats_;
};

}  // namespace ezy::n64
