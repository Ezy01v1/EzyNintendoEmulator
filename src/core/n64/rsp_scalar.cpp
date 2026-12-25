#include "n64/rsp_regs.hpp"

#include <algorithm>

namespace ezy::n64 {

namespace {

// MFC0 from the semaphore stalls the pipeline three RSP cycles until the value is there: with
// its own, four, which are six of the CPU and leave the step parity as it was. The CIC 6105's IPL3
// counts on it: its RSP code counts reads down from two million while the CPU loads the game,
// and Ocarina of Time later checks that count and spoils its own memory if it is not a console's.
bool stalls(std::uint32_t word) { return (word & 0xFFE0FFFF) == 0x40003800; }
constexpr std::uint64_t kStalledCycles = 6;

// What an instruction left to the interpreter does to a loop that waits for something.
// MFC0 of a register that only an event, the CPU or the RSP's own MTC0 changes:
// SP_STATUS, SP_DMA_FULL, SP_DMA_BUSY, DPC_START, DPC_END, DPC_CURRENT, DPC_STATUS.
bool polls(std::uint32_t word) {
    if ((word & 0xFFE007FF) != 0x40000000) return false;
    const unsigned rd = (word >> 11) & 31;
    return (rd >= 4 && rd <= 6) || (rd >= 8 && rd <= 11);
}

// It changes nothing but general registers and the PC, and always in the same way.
bool repeatable(std::uint32_t word) {
    const unsigned op = word >> 26;
    if (op == 0) return (word & 63) != 0x0D;  // not BREAK
    return op < 0x10 || (op >= 0x20 && op <= 0x27) || polls(word);
}

// Finds a loop that waits: the RSP is again as it was, having only done repeatable things. Until
// something outside it happens it will go round in the same time. Compares with one earlier
// visit, kept for 1, 2, 4... visits (Brent's algorithm), so that loops of any length are found.
struct WaitLoop {
    std::array<std::uint32_t, 32> gpr{};
    std::uint32_t pc = 0, next_pc = 0;
    bool short_step = false;
    std::uint64_t when = 0;
    unsigned visits = 0, limit = 0;  // limit 0: nothing kept

    void forget() { limit = 0; }
    // The time the loop takes, or 0.
    std::uint64_t visit(const std::array<std::uint32_t, 32>& now_gpr, std::uint32_t now_pc, std::uint32_t now_next_pc,
                        bool now_short_step, std::uint64_t now) {
        if (limit != 0 && pc == now_pc && next_pc == now_next_pc && short_step == now_short_step && gpr == now_gpr) {
            return now - when;
        }
        if (limit == 0 || ++visits == limit) {
            gpr = now_gpr, pc = now_pc, next_pc = now_next_pc, short_step = now_short_step, when = now;
            visits = 0, limit = limit == 0 ? 1 : limit * 2;
        }
        return 0;
    }
};

}  // namespace

void RspRegs::step(Mi& mi, Rdp& rdp, Scheduler& scheduler, std::uint64_t when) {
    if (sp_status_ & kHalt) return;
    if (jit_) jit_->record_fallback();

    const std::uint32_t pc = sp_pc_ & kPcMask;
    std::uint32_t word = 0;
    for (unsigned i = 0; i < 4; ++i) word = (word << 8) | mem_[0x1000 + pc + i];

    sp_pc_ = next_pc_ & kPcMask;
    next_pc_ = (sp_pc_ + 4) & kPcMask;
    execute_scalar(word, pc, mi, rdp, scheduler, when);
    gpr_[0] = 0;

    if (sp_status_ & kSingleStep) sp_status_ |= kHalt;
    if (!(sp_status_ & kHalt)) {
        const bool stalled = stalls(word);
        scheduler.schedule(EventType::RspStep, when + (stalled ? kStalledCycles : short_step_ ? 1 : 2));
        if (!stalled) short_step_ = !short_step_;
    }
}

// The same as step() followed by take_rsp_step() for as long as it succeeds, but with the
// RSP's time kept here instead of a round trip through the scheduler per instruction. The
// bound on the other events is re-read every time, since the RSP itself can schedule some
// (SP DMA, RDP commands). Stops after the first step that raises the interrupt line if
// stop_on_line, returning that step's time.
std::optional<std::uint64_t> RspRegs::run(Mi& mi, Rdp& rdp, Scheduler& scheduler, std::uint64_t when,
                                          bool stop_on_line) {
    WaitLoop loop;
    for (;;) {
        if (sp_status_ & kHalt) return std::nullopt;
#if EZY_N64_RSP_JIT
        // A block runs if all of its steps would: the last one is due and before every other event.
        if (jit_active() && !(sp_status_ & kSingleStep) && !(stop_on_line && mi.line()) &&
            next_pc_ == ((sp_pc_ + 4) & kPcMask)) {
            if (jit_generation_ != imem_generation_) {
                jit_->invalidate();
                jit_generation_ = imem_generation_;
            }
            const std::uint64_t limit = std::min(scheduler.now() + 1, scheduler.others_bound());
            // Steps take two and one cycles in turn. No block changes the limit, IMEM or the status.
            bool short_step = short_step_;
            const auto cycles = [&short_step](std::uint32_t steps) {
                return std::uint64_t{steps / 2} * 3 + ((steps & 1) ? (short_step ? 1 : 2) : 0);
            };
            const auto imem = std::span<const std::uint8_t, 0x2000>(mem_).subspan<0x1000, 0x1000>();
            std::uint32_t at = sp_pc_, instructions = 0;
            bool repeatable = true;
            for (;;) {
                const RspJit::Block& block = jit_->find(at, imem);
                if (!block.function || when + cycles(block.instructions - 1) >= limit) break;
                at = block.function(gpr_.data(), mem_.data(), &vector_) & kPcMask;
                when += cycles(block.instructions);
                short_step ^= (block.instructions & 1) != 0;
                instructions += block.instructions;
                repeatable &= block.repeatable;
                if (when >= limit) break;
            }
            if (instructions != 0) {
                sp_pc_ = at;
                next_pc_ = (at + 4) & kPcMask;
                short_step_ = short_step;
                jit_->ran(instructions);
                if (!repeatable) loop.forget();
                if (when >= limit) {
                    scheduler.schedule(EventType::RspStep, when);
                    return std::nullopt;
                }
            }
        }
#endif
        if (jit_) jit_->record_fallback();
        const std::uint32_t pc = sp_pc_ & kPcMask;
        const std::uint8_t* imem = mem_.data() + 0x1000 + pc;
        const std::uint32_t word = (std::uint32_t{imem[0]} << 24) | (imem[1] << 16) | (imem[2] << 8) | imem[3];
        // MFC0 of an SP register: maybe the start of a DMA wait loop.
        if ((word & 0xFFE007FF) == 0x40000000 && !(sp_status_ & kSingleStep) && !(stop_on_line && mi.line())) {
            const std::uint64_t limit = std::min(scheduler.now() + 1, scheduler.others_bound());
            if (skip_dma_wait(word, pc, when, limit) && when >= limit) {
                scheduler.schedule(EventType::RspStep, when);
                return std::nullopt;
            }
        }
        // Any other wait, such as for room in the RDP's list (Donkey Kong 64): jumps over the
        // rounds that end before anything else happens.
        if (!repeatable(word)) {
            loop.forget();
        } else if (polls(word) && !(sp_status_ & kSingleStep) && !(stop_on_line && mi.line())) {
            if (const std::uint64_t round = loop.visit(gpr_, sp_pc_, next_pc_, short_step_, when)) {
                const std::uint64_t limit = std::min(scheduler.now() + 1, scheduler.others_bound());
                if (when < limit) {
                    const std::uint64_t rounds = (limit - 1 - when) / round;
                    when += rounds * round;
                    skipped_wait_rounds_ += rounds;
                }
                loop.forget();
            }
        }
        sp_pc_ = next_pc_ & kPcMask;
        next_pc_ = (sp_pc_ + 4) & kPcMask;
        execute_scalar(word, pc, mi, rdp, scheduler, when);
        gpr_[0] = 0;

        if (sp_status_ & kSingleStep) sp_status_ |= kHalt;
        if (sp_status_ & kHalt) return stop_on_line && mi.line() ? std::optional{when} : std::nullopt;
        const bool stalled = stalls(word);
        const std::uint64_t next = when + (stalled ? kStalledCycles : short_step_ ? 1 : 2);
        if (!stalled) short_step_ = !short_step_;
        if (stop_on_line && mi.line()) {
            scheduler.schedule(EventType::RspStep, next);
            return when;
        }
        if (next > scheduler.now() || next >= scheduler.others_bound()) {
            scheduler.schedule(EventType::RspStep, next);
            return std::nullopt;
        }
        when = next;
    }
}

// Microcode waits for its own SP DMA with
//     loop: mfc0 rt, SP_DMA_BUSY (or SP_DMA_FULL)
//           bne  rt, $zero, loop
//           nop
// Nothing it reads can change before the next SP DMA event, and `limit` (the CPU's time + 1,
// or the bound on every other event) is never after that. So every whole iteration whose
// last instruction would still run before `limit` is skipped here, leaving the registers,
// PC, step parity and time exactly as stepping them would. `when` (< limit) is the time of
// the MFC0 at `pc`; on return it is the time of the next one, which the caller still runs
// if it is before `limit`.
bool RspRegs::skip_dma_wait(std::uint32_t word, std::uint32_t pc, std::uint64_t& when, std::uint64_t limit) {
    const unsigned rt = (word >> 16) & 31, rd = (word >> 11) & 31;
    if (rt == 0 || (rd != 5 && rd != 6) || next_pc_ != ((pc + 4) & kPcMask)) return false;
    const auto imem_word = [this](std::uint32_t address) {
        const std::uint8_t* bytes = mem_.data() + 0x1000 + (address & kPcMask);
        return (std::uint32_t{bytes[0]} << 24) | (bytes[1] << 16) | (bytes[2] << 8) | bytes[3];
    };
    const std::uint32_t branch = imem_word(pc + 4);  // BNE back to pc, either operand order
    if ((branch != (0x1400FFFEU | rt << 21) && branch != (0x1400FFFEU | rt << 16)) || imem_word(pc + 8) != 0) {
        return false;
    }
    const std::uint32_t value = read_sp(rd * 4);  // SP_DMA_FULL / SP_DMA_BUSY: no side effects
    if (value == 0 || when + 3 >= limit) return false;

    // Steps take 1 and 2 cycles in turn, so the three instructions of an iteration take 4
    // or 5 cycles, alternating, and its NOP runs 3 cycles after its MFC0. Iteration i starts
    // 9 * (i / 2) cycles in, plus `odd_start` if i is odd, and runs whole if its NOP's time
    // is before `limit`, that is, if it starts at most `room` cycles in.
    const std::uint64_t odd_start = short_step_ ? 4 : 5;
    const std::uint64_t room = limit - 4 - when;
    const std::uint64_t count = room / 9 + 1 + (room >= odd_start ? (room - odd_start) / 9 + 1 : 0);
    when += 9 * (count / 2) + ((count & 1) ? odd_start : 0);
    if (count & 1) short_step_ = !short_step_;
    gpr_[rt] = value;
    skipped_dma_wait_iterations_ += count;
    return true;
}

std::uint32_t RspRegs::load_dmem(std::uint32_t address, unsigned width) const {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < width; ++i) value = (value << 8) | mem_[(address + i) & 0xFFF];
    return value;
}

void RspRegs::store_dmem(std::uint32_t address, unsigned width, std::uint32_t value) {
    for (unsigned i = 0; i < width; ++i) {
        mem_[(address + i) & 0xFFF] = static_cast<std::uint8_t>(value >> (8 * (width - i - 1)));
    }
}

void RspRegs::execute_scalar(std::uint32_t word, std::uint32_t pc, Mi& mi, Rdp& rdp, Scheduler& scheduler,
                             std::uint64_t when) {
    const unsigned rs = (word >> 21) & 31, rt = (word >> 16) & 31, rd = (word >> 11) & 31;
    const std::uint32_t source = gpr_[rs];
    const auto signed_source = static_cast<std::int32_t>(source);
    std::uint32_t& target = gpr_[rt];
    const std::uint32_t immediate = word & 0xFFFF;
    const auto signed_immediate = static_cast<std::int16_t>(immediate);
    const auto offset = static_cast<std::uint32_t>(signed_immediate);
    const std::uint32_t address = source + offset;
    const std::uint32_t branch_pc = (pc + 4 + offset * 4) & kPcMask;

    switch (word >> 26) {
        case 0x00: execute_special(word, pc, mi); break;
        case 0x01:  // BLTZ, BGEZ and their link forms
            if (rt == 0 || rt == 1 || rt == 16 || rt == 17) {
                if (rt & 16) gpr_[31] = (pc + 8) & kPcMask;
                if ((signed_source >= 0) == ((rt & 1) != 0)) next_pc_ = branch_pc;
            }
            break;
        case 0x03: gpr_[31] = (pc + 8) & kPcMask; [[fallthrough]];  // JAL
        case 0x02: next_pc_ = (word << 2) & kPcMask; break;         // J
        case 0x04: if (source == target) next_pc_ = branch_pc; break;  // BEQ
        case 0x05: if (source != target) next_pc_ = branch_pc; break;  // BNE
        case 0x06: if (signed_source <= 0) next_pc_ = branch_pc; break;  // BLEZ
        case 0x07: if (signed_source > 0) next_pc_ = branch_pc; break;   // BGTZ
        case 0x08: case 0x09: target = address; break;  // ADDI / ADDIU (no overflow trap)
        case 0x0A: target = signed_source < signed_immediate; break;  // SLTI
        case 0x0B: target = source < offset; break;  // SLTIU
        case 0x0C: target = source & immediate; break;  // ANDI
        case 0x0D: target = source | immediate; break;  // ORI
        case 0x0E: target = source ^ immediate; break;  // XORI
        case 0x0F: target = immediate << 16; break;     // LUI
        case 0x10: {  // MFC0 / MTC0 access the same SP and DP registers as the CPU
            const std::uint32_t reg = (rd & 7) * 4;
            if (rs == 0) {
                target = (rd & 8) ? rdp.read(reg, when) : read_sp(reg);
            } else if (rs == 4) {
                if (rd & 8) rdp.write(reg, target, scheduler, when);
                else write_sp(reg, target, mi, scheduler, when);
            }
            break;
        }
        case 0x12: vector_.execute(word, target); break;  // COP2
        case 0x20: target = static_cast<std::uint32_t>(static_cast<std::int8_t>(load_dmem(address, 1))); break;  // LB
        case 0x21: target = static_cast<std::uint32_t>(static_cast<std::int16_t>(load_dmem(address, 2))); break;  // LH
        case 0x23: case 0x27: target = load_dmem(address, 4); break;  // LW / LWU
        case 0x24: target = load_dmem(address, 1); break;  // LBU
        case 0x25: target = load_dmem(address, 2); break;  // LHU
        case 0x28: store_dmem(address, 1, target); break;  // SB
        case 0x29: store_dmem(address, 2, target); break;  // SH
        case 0x2B: store_dmem(address, 4, target); break;  // SW
        case 0x32: case 0x3A:  // LWC2 / SWC2
            vector_.access_memory(word, source, std::span(mem_).first<0x1000>());
            break;
        default: break;
    }
}

void RspRegs::execute_special(std::uint32_t word, std::uint32_t pc, Mi& mi) {
    const std::uint32_t lhs = gpr_[(word >> 21) & 31], rhs = gpr_[(word >> 16) & 31];
    std::uint32_t& dest = gpr_[(word >> 11) & 31];
    const unsigned shift = (word >> 6) & 31, variable_shift = lhs & 31;
    const auto signed_lhs = static_cast<std::int32_t>(lhs), signed_rhs = static_cast<std::int32_t>(rhs);

    switch (word & 63) {
        case 0x00: dest = rhs << shift; break;  // SLL
        case 0x02: dest = rhs >> shift; break;  // SRL
        case 0x03: dest = static_cast<std::uint32_t>(signed_rhs >> shift); break;  // SRA
        case 0x04: dest = rhs << variable_shift; break;  // SLLV
        case 0x06: dest = rhs >> variable_shift; break;  // SRLV
        case 0x07: dest = static_cast<std::uint32_t>(signed_rhs >> variable_shift); break;  // SRAV
        case 0x09: dest = (pc + 8) & kPcMask; [[fallthrough]];  // JALR
        case 0x08: next_pc_ = lhs & kPcMask; break;  // JR
        case 0x0D:  // BREAK
            sp_status_ |= kHalt | kBroke;
            if (sp_status_ & kInterruptOnBreak) mi.raise(MiInterrupt::Sp);
            break;
        case 0x20: case 0x21: dest = lhs + rhs; break;  // ADD / ADDU
        case 0x22: case 0x23: dest = lhs - rhs; break;  // SUB / SUBU
        case 0x24: dest = lhs & rhs; break;  // AND
        case 0x25: dest = lhs | rhs; break;  // OR
        case 0x26: dest = lhs ^ rhs; break;  // XOR
        case 0x27: dest = ~(lhs | rhs); break;  // NOR
        case 0x2A: dest = signed_lhs < signed_rhs; break;  // SLT
        case 0x2B: dest = lhs < rhs; break;  // SLTU
        default: break;
    }
}

}  // namespace ezy::n64
