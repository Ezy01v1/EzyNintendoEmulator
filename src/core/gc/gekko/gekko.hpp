#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>

#include "gc/gekko/cpu_bus.hpp"

namespace ezy::gc {

// The emulator stops with this instead of guessing: an unimplemented instruction or an
// unknown SPR (word_or_address = the instruction word), an address with nothing behind it
// (word_or_address = the address).
struct GekkoError : std::runtime_error {
    GekkoError(const std::string& what, std::uint32_t pc_, std::uint32_t word_or_address_);
    std::uint32_t pc;
    std::uint32_t word_or_address;

protected:
    struct FullMessage {};
    GekkoError(FullMessage, const std::string& message, std::uint32_t pc_, std::uint32_t word_or_address_)
        : std::runtime_error(message), pc(pc_), word_or_address(word_or_address_) {}
};

// A physical address with nothing behind it, or an access a device does not take (thrown by
// the bus: Memory, its MMIO dispatch). The bus does not know the pc, so Gekko::step() catches
// it and throws it again with the executing instruction's pc (pc_known = true): that is the
// instruction whose fetch or data access failed. Thrown from outside step() (the HLE boot,
// code using Gekko::bus(), a peripheral's DMA) it keeps pc_known = false and pc = 0.
struct BusError : GekkoError {
    // From the bus: word_or_address = the physical address.
    BusError(const std::string& what_detail, std::uint32_t address);
    // The same error, caused by the instruction at `at_pc`.
    BusError(const BusError& from_bus, std::uint32_t at_pc);
    std::string detail;
    bool pc_known;
};

// A device register that is not modeled: with Omissions, it reads 0 and ignores writes.
struct UnmodeledRegister : BusError {
    using BusError::BusError;
};

// Special-purpose register numbers (as mfspr/mtspr encode them, halves already swapped).
namespace spr {
inline constexpr int kXer = 1, kLr = 8, kCtr = 9, kDsisr = 18, kDar = 19, kDec = 22, kSdr1 = 25, kSrr0 = 26, kSrr1 = 27;
inline constexpr int kTbl = 268, kTbu = 269;  // time base reads (mftb)
inline constexpr int kSprg0 = 272;            // SPRG0..3 = 272..275
inline constexpr int kTblWrite = 284, kTbuWrite = 285, kPvr = 287;
inline constexpr int kIbat0u = 528;  // IBAT0U, IBAT0L, IBAT1U ... IBAT3L = 528..535
inline constexpr int kDbat0u = 536;  // DBAT0U ... DBAT3L = 536..543
inline constexpr int kIbat4u = 560, kDbat4u = 568;  // the Broadway's second four of each side
inline constexpr int kIbat0l = kIbat0u + 1, kDbat0l = kDbat0u + 1, kDbat1u = kDbat0u + 2, kDbat1l = kDbat0u + 3;
inline constexpr int kGqr0 = 912;  // GQR0..7 = 912..919
inline constexpr int kHid2 = 920, kWpar = 921, kDmaU = 922, kDmaL = 923;
// The performance monitor (750 manual, "Performance Monitor"): MMCR0, PMC1, PMC2, SIA, MMCR1,
// PMC3, PMC4 at 952..958, and their user-level read-only copies UMMCR0 ... UPMC4 at 936..942.
inline constexpr int kUmmcr0 = 936, kMmcr0 = 952, kPerfMonitorCount = 7;
inline constexpr int kHid0 = 1008, kHid1 = 1009, kHid4 = 1011, kL2cr = 1017;
}  // namespace spr

// One floating-point register: the Gekko's FPRs hold two halves. Double-precision
// instructions use ps0 only; single-precision ones write their result to both; the paired
// singles work on both lanes. Kept as host doubles whose bits are the register's bits (NaN
// payloads included: values are only copied, never converted, unless an instruction says so).
struct PairedSingle {
    double ps0 = 0.0;
    double ps1 = 0.0;
};

// The architected state, kept in one plain struct so a future JIT can address it directly.
struct GekkoState {
    std::array<std::uint32_t, 32> gpr{};
    std::array<PairedSingle, 32> fpr{};
    std::uint32_t fpscr = 0;
    std::uint32_t pc = 0;   // the instruction executing (between steps: the next to execute)
    std::uint32_t npc = 0;  // while an instruction executes: the one after it
    std::uint32_t cr = 0, xer = 0, lr = 0, ctr = 0, msr = 0;
    std::uint32_t srr0 = 0, srr1 = 0, dar = 0, dsisr = 0, dec = 0;
    std::uint64_t tb = 0;
    std::array<std::uint32_t, 4> sprg{};
    std::array<std::uint32_t, 8> ibat{}, dbat{};  // [2i] = upper, [2i + 1] = lower word of BAT i
    std::array<std::uint32_t, 8> ibat4{}, dbat4{};  // BATs 4-7, on the Broadway only
    // On the Broadway: how much RAM its BATs show at 0x80000000 + its physical address, cached and
    // read/write, without a hole but the one between MEM1 and MEM2 (ram_shown()). 0: not even MEM1.
    std::uint32_t code_ram = 0, data_ram = 0;
    std::array<std::uint32_t, 8> gqr{};           // stored here; used by the paired singles
    std::array<std::uint32_t, 16> sr{};           // segments, for what no BAT maps
    std::uint32_t sdr1 = 0;                       // where the page table is
    std::uint32_t hid0 = 0, hid1 = 0, hid2 = 0, hid4 = 0, wpar = 0, dmau = 0, dmal = 0, l2cr = 0;
    std::array<std::uint32_t, 7> perf_monitor{};  // MMCR0, PMC1, PMC2, SIA, MMCR1, PMC3, PMC4
    bool reservation = false;               // lwarx/stwcx.
    std::uint32_t reservation_address = 0;  // the EA lwarx used; stwcx. stores only to the same one
    bool external_interrupt = false;   // the level of the interrupt line (PI)
    bool decrementer_pending = false;  // DEC went from >= 0 to negative; taken when MSR[EE]
    // Only within native code: what FPSCR[FPRF] still has to be set from (gekko_jit.cpp).
    struct alignas(16) LateFprf {
        static constexpr std::uint64_t kNone = ~std::uint64_t{0};
        std::uint64_t result = kNone;
        std::uint32_t compare = 0, unused = 0;
    } late_fprf;
};

class Gekko;
// An instruction handler (gekko_integer.cpp, gekko_fpu.cpp, gekko_paired.cpp).
using GekkoOp = void (*)(Gekko&, std::uint32_t);
struct GekkoDecodeTables;

// The IBM Gekko (PowerPC 750CXe derivative), interpreted one instruction per step(). This is
// the reference the future JIT is checked against, so semantics follow the PowerPC
// Programming Environments manual (PEM) and the 750 user manual; where the Gekko differs,
// the code says so.
class Gekko {
public:
    static constexpr std::uint32_t kPvr = 0x00083214, kBroadwayPvr = 0x00087102;

    // MSR bits (PEM numbering: bit 0 is the MSB).
    static constexpr std::uint32_t kMsrPow = 1u << 18, kMsrIle = 1u << 16, kMsrEe = 1u << 15, kMsrPr = 1u << 14,
                                   kMsrFp = 1u << 13, kMsrMe = 1u << 12, kMsrFe0 = 1u << 11, kMsrSe = 1u << 10,
                                   kMsrBe = 1u << 9, kMsrFe1 = 1u << 8, kMsrIp = 1u << 6, kMsrIr = 1u << 5,
                                   kMsrDr = 1u << 4, kMsrRi = 1u << 1, kMsrLe = 1u;
    // XER bits.
    static constexpr std::uint32_t kXerSo = 0x80000000, kXerOv = 0x40000000, kXerCa = 0x20000000;
    static constexpr std::uint32_t kXerMask = 0xE000007F;  // SO, OV, CA and the string byte count
    // SRR1 cause bits of a program exception.
    static constexpr std::uint32_t kProgramIllegal = 0x00080000, kProgramPrivileged = 0x00040000,
                                   kProgramTrap = 0x00020000;
    // DSISR bits of a DSI.
    static constexpr std::uint32_t kDsisrNoTranslation = 0x40000000, kDsisrProtection = 0x08000000,
                                   kDsisrStore = 0x02000000, kDsisrDirectStore = 0x80000000;
    // HID0[ICE]/[DCE]: instruction and data caches enabled. No cache is modeled, but dcbz and
    // dcbz_l raise alignment while DCE = 0, as on the 750.
    static constexpr std::uint32_t kHid0Ice = 0x00008000, kHid0Dce = 0x00004000;
    // HID0[ICFI]/[DCFI]: flash-invalidate the instruction / data cache. They clear themselves
    // once the invalidation starts, so they always read as 0.
    static constexpr std::uint32_t kHid0Icfi = 0x00000800, kHid0Dcfi = 0x00000400;
    // HID2: LSQE (psq_l[u]/psq_st[u] legal), WPE (write-gather pipe), PSE (paired singles), LCE
    // (the locked cache is enabled: dcbz_l is legal).
    // The MMCR fields that make the performance monitor count or interrupt (750 manual, PEM bit
    // numbers): MMCR0 ENINT (5), PMC1INTCONTROL (16), PMCINTCONTROL (17), PMC1SELECT (19-25),
    // PMC2SELECT (26-31); MMCR1 PMC3SELECT (0-4), PMC4SELECT (5-9).
    static constexpr std::uint32_t kMmcr0Counting = 0x04000000 | 0x00008000 | 0x00004000 | 0x00001FC0 | 0x0000003F;
    static constexpr std::uint32_t kMmcr1Counting = 0xF8000000 | 0x07C00000;
    static constexpr std::uint32_t kHid2Lsqe = 0x80000000, kHid2Wpe = 0x40000000, kHid2Pse = 0x20000000,
                                   kHid2Lce = 0x10000000;
    // FPSCR bits (PEM 2.1.4). FEX and VX are summaries the CPU computes; the rest are stored.
    static constexpr std::uint32_t kFpscrFx = 0x80000000, kFpscrFex = 0x40000000, kFpscrVx = 0x20000000,
                                   kFpscrOx = 0x10000000, kFpscrUx = 0x08000000, kFpscrZx = 0x04000000,
                                   kFpscrXx = 0x02000000, kFpscrVxsnan = 0x01000000, kFpscrVxisi = 0x00800000,
                                   kFpscrVxidi = 0x00400000, kFpscrVxzdz = 0x00200000, kFpscrVximz = 0x00100000,
                                   kFpscrVxvc = 0x00080000, kFpscrFr = 0x00040000, kFpscrFi = 0x00020000,
                                   kFpscrFprf = 0x0001F000, kFpscrFpcc = 0x0000F000, kFpscrVxsoft = 0x00000400,
                                   kFpscrVxsqrt = 0x00000200, kFpscrVxcvi = 0x00000100, kFpscrVe = 0x00000080,
                                   kFpscrOe = 0x00000040, kFpscrUe = 0x00000020, kFpscrZe = 0x00000010,
                                   kFpscrXe = 0x00000008, kFpscrNi = 0x00000004, kFpscrRn = 0x00000003;
    // The invalid-operation bits (any of them sets VX), and every sticky exception bit.
    static constexpr std::uint32_t kFpscrVxAny = kFpscrVxsnan | kFpscrVxisi | kFpscrVxidi | kFpscrVxzdz |
                                                 kFpscrVximz | kFpscrVxvc | kFpscrVxsoft | kFpscrVxsqrt |
                                                 kFpscrVxcvi;
    static constexpr std::uint32_t kFpscrAnyException = kFpscrOx | kFpscrUx | kFpscrZx | kFpscrXx | kFpscrVxAny;
    // Bit 20 is reserved and reads as 0.
    static constexpr std::uint32_t kFpscrWritable = 0xFFFFF7FF;
    // FPSCR with its summary bits recomputed: VX = any VX* bit; FEX = any exception bit whose
    // enable (VE, OE, UE, ZE, XE: 22 bits lower) is set.
    static constexpr std::uint32_t fpscr_with_summary(std::uint32_t value) {
        value &= ~(kFpscrVx | kFpscrFex);
        if ((value & kFpscrVxAny) != 0) value |= kFpscrVx;
        if (((value >> 22) & value & (kFpscrVe | kFpscrOe | kFpscrUe | kFpscrZe | kFpscrXe)) != 0) value |= kFpscrFex;
        return value;
    }

    // The exceptions this core takes, by vector offset.
    enum class Exception : std::uint32_t {
        SystemReset = 0x100,
        Dsi = 0x300,
        Isi = 0x400,
        External = 0x500,
        Alignment = 0x600,
        Program = 0x700,
        FpUnavailable = 0x800,
        Decrementer = 0x900,
        Syscall = 0xC00,
    };

    enum class BatResult { Hit, Miss, Protection };

    // Optional instruction span starts at physical address zero and stays stable for the CPU's lifetime.
    explicit Gekko(CpuBus& bus, std::span<const std::uint8_t> instruction_ram = {});
    // Direct data access to ordinary RAM starting at physical zero. The mapping must
    // stay valid until replaced. An empty span restores bus access for all data.
    void set_fastmem(std::span<std::uint8_t> ram);

    // The Wii's Broadway: a Gekko with eight BATs a side and its own version. Resets it.
    void set_broadway(bool on) {
        broadway_ = on;
        reset();
    }
    [[nodiscard]] bool broadway() const { return broadway_; }

    // Power-on state: pc at the system reset vector 0xFFF00100, MSR[IP] set, the rest zero.
    void reset();
    // Takes a pending interrupt (external, then decrementer) if MSR[EE] allows it, otherwise
    // fetches and executes one instruction. Returns the CPU cycles used (1).
    int step();

    // The external interrupt line (level-sensitive): taken while high and MSR[EE] = 1.
    void set_external_interrupt(bool level) { s_.external_interrupt = level; }
    // The time base and decrementer advance by `ticks` (one tick per 12 CPU cycles). DEC
    // going from >= 0 to negative requests the decrementer exception.
    void advance_timebase(std::uint64_t ticks);

    // Translation of an effective address. Identity when MSR[IR] (instruction) or MSR[DR]
    // (data) is off. Otherwise the first of the 4 IBAT or DBAT pairs that matches, then the
    // page table; empty when neither maps it or the protection forbids the access. No side
    // effects (neither the TLB nor the table's R and C bits change): the CPU's own accesses
    // turn an empty result into ISI or DSI.
    [[nodiscard]] std::optional<std::uint32_t> translate(std::uint32_t ea, bool instruction, bool write) const;
    // The same with the BATs only: a mapping that lasts until a BAT or MSR changes.
    [[nodiscard]] std::optional<std::uint32_t> translate_block(std::uint32_t ea, bool instruction, bool write) const;
    // tlbie: forgets the pages of the TLB set `ea` selects, on both sides.
    void invalidate_tlb(std::uint32_t ea);
    // For native code: where a data access goes, through the TLB as the CPU's own, or nothing
    // (and nothing changes) if it would raise an exception or stop the emulation.
    [[nodiscard]] std::optional<std::uint32_t> try_data_address(std::uint32_t ea, bool write) noexcept;
    // TLB misses since the start.
    [[nodiscard]] std::uint64_t page_walks() const { return page_walks_; }

    [[nodiscard]] std::uint32_t gpr(int index) const { return s_.gpr[static_cast<std::size_t>(index)]; }
    void set_gpr(int index, std::uint32_t value) { s_.gpr[static_cast<std::size_t>(index)] = value; }
    [[nodiscard]] std::uint32_t pc() const { return s_.pc; }
    void set_pc(std::uint32_t pc) {
        s_.pc = pc;
        s_.npc = pc + 4;
    }
    [[nodiscard]] std::uint32_t msr() const { return s_.msr; }
    // Sets MSR as mtmsr would; a pending interrupt it enables is taken by the next step().
    // POW, ILE/LE, SE/BE and FE0/FE1 are accepted, no effect (see op_mtmsr).
    void set_msr(std::uint32_t value) { s_.msr = value; }
    [[nodiscard]] std::uint32_t cr() const { return s_.cr; }
    void set_cr(std::uint32_t value) { s_.cr = value; }
    [[nodiscard]] std::uint32_t xer() const { return s_.xer; }
    void set_xer(std::uint32_t value) { s_.xer = value & kXerMask; }
    [[nodiscard]] std::uint32_t lr() const { return s_.lr; }
    void set_lr(std::uint32_t value) { s_.lr = value; }
    [[nodiscard]] std::uint32_t ctr() const { return s_.ctr; }
    void set_ctr(std::uint32_t value) { s_.ctr = value; }
    // Floating-point registers: both halves of FPR `index`.
    [[nodiscard]] double ps0(int index) const { return s_.fpr[static_cast<std::size_t>(index)].ps0; }
    [[nodiscard]] double ps1(int index) const { return s_.fpr[static_cast<std::size_t>(index)].ps1; }
    void set_ps(int index, double ps0, double ps1) { s_.fpr[static_cast<std::size_t>(index)] = {ps0, ps1}; }
    [[nodiscard]] std::uint32_t fpscr() const { return s_.fpscr; }
    // Sets FPSCR as mtfsf with every field would: the reserved bit is dropped and FEX/VX are
    // recomputed from the other bits.
    void set_fpscr(std::uint32_t value) { s_.fpscr = fpscr_with_summary(value & kFpscrWritable); }
    // The quantization registers GQR0..7 (also SPRs 912..919).
    [[nodiscard]] std::uint32_t gqr(int index) const { return s_.gqr[static_cast<std::size_t>(index)]; }
    void set_gqr(int index, std::uint32_t value) { s_.gqr[static_cast<std::size_t>(index)] = value; }
    // mfspr/mtspr by number, with their effects (a DEC write can request the exception).
    // Throw GekkoError (word_or_address = the SPR number) for an SPR this core does not
    // model, or a write to a read-only one (PVR, the TBL/TBU read numbers); also an MMCR
    // write that would start performance-monitor counting (word_or_address = the value).
    [[nodiscard]] std::uint32_t spr(int number) const;
    void set_spr(int number, std::uint32_t value);
    [[nodiscard]] GekkoState& state() { return s_; }
    [[nodiscard]] const GekkoState& state() const { return s_; }
    // The physical bus, for code outside the CPU that needs guest memory (the HLE boot, the
    // runner, debuggers): physical addresses, no translation, no exceptions. For an effective
    // address, translate() it first.
    [[nodiscard]] CpuBus& bus() { return bus_; }

    // --- Services for the instruction handlers that cannot fault (the faulting ones are
    // private, reached through GekkoOps in gekko_ops.hpp) ---

    // The instruction cache is modeled only for a loop that clears its own code with dcbz: on the
    // console it goes on from the cache. The apploader ends a game's restart that way, before
    // jumping to the game (the loop at 0x81300594). So before dcbz clears the line at `ea`, one
    // near the pc is kept, and an instruction of zeros, which is illegal, is looked up there.
    static constexpr std::uint32_t kNearCode = 256;
    void keep_fetched_line(std::uint32_t ea);
    [[nodiscard]] std::uint32_t kept_instruction() const;

    // Stops emulation: the executing instruction is not implemented.
    [[noreturn]] void unimplemented(std::uint32_t word) const;
    // Enters an exception handler: SRR0 = srr0; SRR1 = MSR bits 0, 5-9 and 16-31 | cause;
    // MSR keeps ILE, ME and IP, LE = ILE, the rest cleared; pc = vector (0 or 0xFFF00000 base
    // by MSR[IP]). Does not end an executing instruction (raise() does).
    void enter_exception(Exception kind, std::uint32_t srr0, std::uint32_t srr1_cause = 0);
    // CR0 = LT/GT/EQ of the signed result, plus XER[SO].
    void update_cr0(std::uint32_t result) {
        const auto v = static_cast<std::int32_t>(result);
        const std::uint32_t field = v < 0 ? 8u : v > 0 ? 4u : 2u;
        s_.cr = (s_.cr & 0x0FFFFFFF) | ((field | (s_.xer >> 31)) << 28);
    }
    // mfspr/mtspr without the privilege check; false for an unknown (or, for writes,
    // read-only) SPR.
    bool try_read_spr(int number, std::uint32_t& value) const;
    bool try_write_spr(int number, std::uint32_t value);

private:
    // Instruction handlers reach the services below through GekkoOps (gekko_ops.hpp).
    friend struct GekkoOps;

    // These are valid only while step() executes an instruction: a fault enters the exception
    // (SRR0/SRR1/MSR/pc change) and ends the instruction by throwing an internal exception
    // that only step() catches. Called from anywhere else they would corrupt the state and
    // throw an unknown type, hence private; outside code uses bus() and translate().

    // Data accesses at an effective address, translated by the DBATs. A miss or a protection
    // violation raises DSI, which ends the instruction (nothing after it runs). Unaligned
    // accesses are split (a doubleword at a word boundary into two words, anything else into
    // bytes), as the 750 handles them in hardware.
    std::uint8_t read8(std::uint32_t ea);
    std::uint16_t read16(std::uint32_t ea);
    std::uint32_t read32(std::uint32_t ea);
    std::uint64_t read64(std::uint32_t ea);
    void write8(std::uint32_t ea, std::uint8_t value);
    void write16(std::uint32_t ea, std::uint16_t value);
    void write32(std::uint32_t ea, std::uint32_t value);
    void write64(std::uint32_t ea, std::uint64_t value);

    // Takes an exception caused by the executing instruction and ends it: SRR0 = that
    // instruction (the next one for Syscall), SRR1 = MSR | srr1_cause.
    [[noreturn]] void raise(Exception kind, std::uint32_t srr1_cause = 0);
    // Alignment exception for the executing instruction: DAR = ea, DSISR from its encoding.
    [[noreturn]] void raise_alignment(std::uint32_t ea, std::uint32_t word);
    // Program exception (privileged) unless MSR[PR] = 0.
    void require_supervisor() {
        if ((s_.msr & kMsrPr) != 0) raise(Exception::Program, kProgramPrivileged);
    }

    std::uint32_t data_address(std::uint32_t ea, bool write);

    // Translation by segment and page (PEM 7.5, 7.6), for what no BAT maps.
    enum class PageResult : std::uint8_t { Hit, Miss, Protection, NoExecute, DirectStore };
    // A TLB of the 750: 64 sets, selected by EA[14-19], of 2 ways. It holds what the table
    // said until tlbie, like the hardware's: software changes an entry, then invalidates it.
    struct TlbEntry {
        std::uint64_t tag = 0;  // kTlbValid | VSID << 16 | page index
        std::uint32_t page = 0; // the second word of the table entry
        std::uint32_t at = 0;   // its physical address
    };
    static constexpr std::uint64_t kTlbValid = std::uint64_t{1} << 63;
    static constexpr std::uint32_t kPteReferenced = 0x100, kPteChanged = 0x80;
    struct TlbSet {
        std::array<TlbEntry, 2> ways;
        std::uint8_t oldest = 0;
    };
    // Looks the page up in the table: false if it has none. Changes nothing.
    bool find_page(std::uint64_t tag, TlbEntry& entry) const;
    [[nodiscard]] PageResult check_page(std::uint32_t segment, std::uint32_t page, bool write) const;
    // As the CPU does it: through the TLB, setting R and C in the table.
    PageResult page_lookup(std::uint32_t ea, bool instruction, bool write, std::uint32_t& paddr);
    // Through the BATs this processor has.
    [[nodiscard]] BatResult block_lookup(bool instruction, std::uint32_t ea, bool write, std::uint32_t& paddr) const;
    std::array<std::array<TlbSet, 64>, 2> tlb_{};  // data, instructions
    std::uint64_t page_walks_ = 0;
    // A DMAL write with T set: moves lines between MEM1 and the locked cache (gekko.cpp).
    void locked_cache_dma();

    CpuBus& bus_;
    std::span<const std::uint8_t> instruction_ram_;
    std::span<std::uint8_t> data_ram_;
    GekkoState s_;
    bool broadway_ = false;
    const GekkoDecodeTables* tables_;
    struct KeptLine {
        std::uint32_t at = ~0u;  // physical
        std::array<std::uint32_t, 8> words{};
    };
    std::array<KeptLine, 2 * kNearCode / 32 + 1> kept_lines_{};  // the oldest is replaced
    std::size_t next_kept_ = 0;
};

}  // namespace ezy::gc
