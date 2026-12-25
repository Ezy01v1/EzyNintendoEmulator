#include <doctest/doctest.h>
#include "n64/rsp_regs.hpp"
#include "n64/rsp_jit.hpp"
#include "mips_asm.hpp"
#include "common/state.hpp"
#include <algorithm>
#include <array>
#include <optional>
#include <vector>

#if defined(EZY_N64_RSP_JIT) && !EZY_N64_RSP_JIT
TEST_CASE("RSP JIT excluded build provides the interpreter fallback without AsmJit") {
    ezy::n64::RspJit jit;
    CHECK_FALSE(jit.available());
    ezy::n64::RspRegs requested(ezy::n64::RspMode::Jit);
    CHECK_FALSE(requested.jit_active());
}
#endif

TEST_CASE("RSP bounded memory writes preserve bank wrapping and mirrored offsets") {
    ezy::n64::RspRegs rsp;
    const std::array<std::uint8_t, 4> bytes{0x12, 0x34, 0x56, 0x78};
    rsp.write_memory(0x1FFE, bytes);
    CHECK(rsp.read_memory8(0x1FFE) == 0x12);
    CHECK(rsp.read_memory8(0x1FFF) == 0x34);
    CHECK(rsp.read_memory8(0) == 0x56);
    CHECK(rsp.read_memory8(1) == 0x78);
    CHECK(rsp.read_memory8(0x3FFE) == 0x12);
    rsp.write_memory(0xFFF, bytes);
    CHECK(rsp.read_memory8(0xFFF) == 0x12);
    CHECK(rsp.read_memory8(0x1000) == 0x34);
    CHECK(rsp.dmem()[0xFFF] == 0x12);
}

#if !defined(EZY_N64_RSP_JIT) || EZY_N64_RSP_JIT
#include <asmjit/x86.h>

TEST_CASE("RSP JIT dependency allocates and executes native x64 code") {
    asmjit::JitRuntime runtime;
    asmjit::CodeHolder code;
    REQUIRE(static_cast<unsigned>(code.init(runtime.environment(), runtime.cpu_features())) == 0);
    asmjit::x86::Assembler assembler(&code);
    REQUIRE(static_cast<unsigned>(assembler.mov(asmjit::x86::eax, 42)) == 0);
    REQUIRE(static_cast<unsigned>(assembler.ret()) == 0);
    int (*function)() = nullptr;
    REQUIRE(static_cast<unsigned>(runtime.add(&function, &code)) == 0);
    REQUIRE(function != nullptr);
    CHECK(function() == 42);
    CHECK(static_cast<unsigned>(runtime.release(function)) == 0);
}

TEST_CASE("RSP JIT allocation denial safely leaves execution to the interpreter") {
    ezy::n64::RspJit denied(true);
    CHECK_FALSE(denied.available());
}

TEST_CASE("RSP selected JIT executes and recompiles modified instruction memory") {
    using namespace ezy::n64;
    RspRegs rsp(RspMode::Jit);
    REQUIRE(rsp.jit_active());
    Mi mi;
    Rdp rdp;
    Scheduler scheduler;
    const auto program = [&](unsigned constant) {
        const std::array words{mips::addiu(1,0,static_cast<int>(constant)),mips::sw(1,0,0),mips::r(0,0,0,0,0,13)};
        for(unsigned w=0;w<words.size();++w) {
            std::array<std::uint8_t,4> bytes{};
            for(unsigned b=0;b<4;++b) bytes[b]=static_cast<std::uint8_t>(words[w]>>(24-b*8));
            rsp.write_memory(0x1000+w*4,bytes);
        }
    };
    const auto run = [&](std::uint64_t bound) {
        rsp.write_sp(0x40000,0,mi,scheduler,scheduler.now());
        rsp.write_sp(0x10,5,mi,scheduler,scheduler.now());
        scheduler.advance_to(bound);
        while(const auto due=scheduler.pop_due()) rsp.run(mi,rdp,scheduler,due->when,false);
    };
    program(17); run(100);
    CHECK(rsp.read_memory8(3)==17);
    CHECK(rsp.jit_stats().native_instructions>=2);
    const auto invalidations=rsp.jit_stats().invalidations;
    program(42); run(200);
    CHECK(rsp.read_memory8(3)==42);
    CHECK(rsp.jit_stats().invalidations>invalidations);
}

TEST_CASE("RSP JIT arithmetic aliases and wrapped loads match the interpreter") {
    using namespace ezy::n64;
    RspRegs reference(RspMode::Interpreter),native(RspMode::Jit);
    REQUIRE(native.jit_active());
    Scheduler a,b;
    Mi ma,mb;
    Rdp ra,rb;
    std::vector<std::uint32_t> words;
    std::uint32_t random=0xF00DFEED;
    for(int reg=1;reg<32;++reg) {
        random^=random<<13; random^=random>>17; random^=random<<5;
        words.push_back(mips::lui(reg,static_cast<int>(random>>16)));
        words.push_back(mips::ori(reg,reg,static_cast<int>(random&0xFFFF)));
    }
    for(int fn : {0,2,3,4,6,7,0x20,0x21,0x22,0x23,0x24,0x25,0x26,0x27,0x2A,0x2B})
        for(int dest : {0,1,2,5}) words.push_back(mips::r(0,1,2,dest,31,fn));
    for(int op=8;op<=15;++op)
        for(int immediate : {-32768,-1,0,32767}) words.push_back(mips::i(op,3,3,immediate));
    for(int offset : {-1,0,1,2,3}) {
        words.push_back(mips::addiu(1,0,0xFFD));
        words.push_back(mips::lui(2,0xABCD));
        words.push_back(mips::ori(2,2,0xEF98));
        for(int op : {0x28,0x29,0x2B,0x20,0x24,0x21,0x25,0x23,0x27})
            words.push_back(mips::i(op,1,(op>=0x28)?2:4,offset));
    }
    words.push_back(mips::r(0,0,0,0,0,13));
    std::vector<std::uint8_t> bytes;
    for(auto word:words) for(unsigned i=0;i<4;++i) bytes.push_back(static_cast<std::uint8_t>(word>>(24-8*i)));
    reference.write_memory(0x1000,bytes); native.write_memory(0x1000,bytes);
    reference.write_sp(0x10,0x101,ma,a,0); native.write_sp(0x10,0x101,mb,b,0);
    a.schedule(EventType::ViLine,17); b.schedule(EventType::ViLine,17);
    for(std::uint64_t bound=0;bound<words.size()*2+10;bound+=7) {
        CAPTURE(bound);
        a.advance_to(bound); b.advance_to(bound);
        while(auto event=a.pop_due()) if(event->type==EventType::RspStep) reference.step(ma,ra,a,event->when);
        while(auto event=b.pop_due()) if(event->type==EventType::RspStep) native.run(mb,rb,b,event->when,false);
        ezy::StateWriter expected,actual;
        reference.serialize(expected,11,ra); ma.serialize(expected);
        native.serialize(actual,11,rb); mb.serialize(actual);
        CHECK(actual.take()==expected.take());
        CHECK(a.next_event_time()==b.next_event_time());
    }
    CHECK(native.jit_stats().native_instructions>0);
}

TEST_CASE("RSP JIT reuses identical microcode after switching programs at the same PC") {
    using namespace ezy::n64;
    RspRegs rsp(RspMode::Jit);
    REQUIRE(rsp.jit_active());
    Mi mi; Rdp rdp; Scheduler scheduler;
    const auto execute = [&](unsigned value, std::uint64_t bound) {
        // Only the second instruction changes: matching just the entry word is unsafe.
        const std::array words{mips::addiu(1,0,7),mips::addiu(2,0,static_cast<int>(value)),
                              mips::sw(2,0,0),mips::r(0,0,0,0,0,13)};
        std::vector<std::uint8_t> bytes;
        for(auto word:words) for(unsigned b=0;b<4;++b)
            bytes.push_back(static_cast<std::uint8_t>(word>>(24-b*8)));
        rsp.write_memory(0x1000,bytes);
        rsp.write_sp(0x40000,0,mi,scheduler,scheduler.now());
        rsp.write_sp(0x10,5,mi,scheduler,scheduler.now());
        scheduler.advance_to(bound);
        while(auto due=scheduler.pop_due()) rsp.run(mi,rdp,scheduler,due->when,false);
        CHECK(rsp.read_memory8(3)==value);
    };
    execute(17,100);
    execute(42,200);
    REQUIRE(rsp.jit_stats().compiled_blocks==2);
    execute(17,300);
    execute(42,400);
    CHECK(rsp.jit_stats().compiled_blocks==2);
}

TEST_CASE("RSP JIT runs a block only if all of its steps are due before every other event") {
    using namespace ezy::n64;
    // Five instructions from cycle 2: at 2, 4, 5, 7 and 8. An event at 8 comes first.
    for (const std::uint64_t event : {8ULL, 9ULL}) {
        CAPTURE(event);
        RspRegs rsp(RspMode::Jit);
        Scheduler scheduler;
        Mi mi;
        Rdp rdp;
        std::vector<std::uint8_t> code;
        for (const auto word : {mips::addiu(1, 0, 1), mips::addiu(1, 1, 1), mips::addiu(1, 1, 1), mips::addiu(1, 1, 1),
                                mips::addiu(1, 1, 1), mips::r(0, 0, 0, 0, 0, 13)}) {
            for (unsigned b = 0; b < 4; ++b) code.push_back(static_cast<std::uint8_t>(word >> (24 - b * 8)));
        }
        rsp.write_memory(0x1000, code);
        rsp.write_sp(0x10, 1, mi, scheduler, 0);
        scheduler.schedule(EventType::RdpWord, event);
        scheduler.advance_to(100);
        const auto due = scheduler.pop_due();
        REQUIRE(due);
        CHECK_FALSE(rsp.run(mi, rdp, scheduler, due->when, false));
        CHECK(rsp.jit_stats().native_instructions == (event == 9 ? 5 : 0));
        CHECK(rsp.read_sp(0x40000) == (event == 9 ? 20 : 16));
        CHECK(scheduler.pending(EventType::RspStep));
    }
}

TEST_CASE("RSP JIT with a pending interrupt to report takes one step") {
    using namespace ezy::n64;
    RspRegs rsp(RspMode::Jit);
    Scheduler scheduler;
    Mi mi;
    Rdp rdp;
    rsp.write_memory(0x1000, std::array<std::uint8_t, 4>{0x24, 0x01, 0x00, 0x01});  // ADDIU r1, r0, 1
    rsp.write_sp(0x10, 1, mi, scheduler, 0);
    mi.write(12, 2);
    mi.raise(MiInterrupt::Sp);
    scheduler.advance_to(100);
    const auto due = scheduler.pop_due();
    REQUIRE(due);
    CHECK(rsp.run(mi, rdp, scheduler, due->when, true) == std::optional<std::uint64_t>{2});
    CHECK(rsp.read_sp(0x40000) == 4);
}

TEST_CASE("RSP JIT stays within its code budget and IMEM's end") {
    using namespace ezy::n64;
    std::array<std::uint8_t, 4096> imem{}, dmem{};
    std::array<std::uint32_t, 32> gpr{};
    RspSimd vector;
    RspJit jit(false, 32 * 1024);
    for (unsigned generation = 0; generation < 3; ++generation) {
        for (std::uint32_t pc = 0; pc < 4096; pc += 4) {
            const auto& block = jit.find(pc, imem);
            REQUIRE(block.function);
            REQUIRE(block.instructions == std::min(64U, (4096 - pc) / 4));
            REQUIRE(block.function(gpr.data(), dmem.data(), &vector) == ((pc + 4 * block.instructions) & 0xFFC));
        }
        jit.invalidate();
    }
    CHECK(jit.available());
    CHECK(jit.stats().cache_flushes > 0);
    RspJit too_small(false, 1);
    CHECK_FALSE(too_small.find(0, imem).function);
    CHECK_FALSE(too_small.available());
}

namespace {

// Random microcode: any instruction the JIT takes and some that it does not, with jumps that stay
// inside, over random registers and memory.
class Microcode {
public:
    explicit Microcode(std::uint32_t seed) : state_(seed * 2654435761U + 1) {}
    std::uint32_t next() {
        state_ ^= state_ << 13, state_ ^= state_ >> 17, state_ ^= state_ << 5;
        return state_;
    }
    std::uint32_t below(std::uint32_t n) { return (next() >> 8) % n; }

    std::uint32_t plain() {
        const auto reg = [this] { return static_cast<int>(below(8)); };
        const auto imm = static_cast<std::int16_t>(next());
        switch (below(10)) {
            case 0: {
                constexpr std::array functions{0, 2, 3, 4, 6, 7, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2A, 0x2B};
                return mips::r(0, reg(), reg(), reg(), static_cast<int>(below(32)), functions[below(16)]);
            }
            case 1: case 2: return mips::i(static_cast<int>(8 + below(8)), reg(), reg(), imm);
            case 3: {
                constexpr std::array loads{0x20, 0x21, 0x23, 0x24, 0x25, 0x27, 0x28, 0x29, 0x2B};
                return mips::i(loads[below(9)], reg(), reg(), imm);
            }
            case 4: case 5: {  // LWC2, SWC2
                const auto op = below(2) ? 0x32U : 0x3AU;
                return op << 26 | below(8) << 21 | below(32) << 16 | below(13) << 11 | below(16) << 7 | below(128);
            }
            case 6: {  // the moves
                constexpr std::array moves{0U, 2U, 4U, 6U};
                return 0x12U << 26 | moves[below(4)] << 21 | below(8) << 16 | below(32) << 11 | below(16) << 7;
            }
            default: return 0x12U << 26 | 1U << 25 | below(16) << 21 | below(32) << 16 | below(32) << 11 | below(32) << 6 | below(64);
        }
    }
    std::vector<std::uint32_t> program() {
        std::vector<std::uint32_t> words;
        while (words.size() < 200) {
            const int reg = static_cast<int>(below(8)), other = static_cast<int>(below(8));
            // Forward, by less than what is left before the final BREAKs.
            const int by = static_cast<int>(1 + below(12));
            switch (below(12)) {
                case 0: words.push_back(mips::i(static_cast<int>(4 + below(4)), reg, other, by)), words.push_back(plain()); break;
                case 1: {
                    constexpr std::array kinds{0, 1, 16, 17};
                    words.push_back(mips::i(1, reg, kinds[below(4)], by)), words.push_back(plain());
                    break;
                }
                case 2: words.push_back(mips::j(static_cast<int>(2 + below(2)), static_cast<std::uint32_t>(4 * (words.size() + 1) + 4 * by))), words.push_back(plain()); break;
                case 3: words.push_back(mips::mfc0(reg, 4)); break;  // SP_STATUS
                default: words.push_back(plain()); break;
            }
        }
        words.resize(240, mips::r(0, 0, 0, 0, 0, 13));
        return words;
    }

private:
    std::uint32_t state_;
};

}  // namespace

TEST_CASE("RSP JIT runs random microcode as the interpreter does") {
    using namespace ezy::n64;
    std::uint64_t native = 0;
    for (std::uint32_t seed = 1; seed <= 300; ++seed) {
        CAPTURE(seed);
        Microcode random(seed);
        const auto words = random.program();
        std::vector<std::uint8_t> memory;
        for (unsigned i = 0; i < 0x1000; ++i) memory.push_back(static_cast<std::uint8_t>(random.next() >> 11));
        for (const auto word : words) for (unsigned b = 0; b < 4; ++b) memory.push_back(static_cast<std::uint8_t>(word >> (24 - b * 8)));
        const auto advance = 5 + random.below(400);
        std::array<std::vector<std::uint8_t>, 2> states;
        std::array<std::optional<std::uint64_t>, 2> next;
        RspRegs reference(RspMode::Interpreter), jit(RspMode::Jit);
        std::array<Scheduler, 2> schedulers;
        std::array<Mi, 2> mis;
        std::array<Rdp, 2> rdps;
        const std::array<RspRegs*, 2> both{&reference, &jit};
        for (unsigned i = 0; i < 2; ++i) {
            both[i]->write_memory(0, memory);
            both[i]->write_sp(0x10, 1, mis[i], schedulers[i], 0);
        }
        for (std::uint64_t bound = advance; bound < 1200; bound += advance) {
            for (unsigned i = 0; i < 2; ++i) {
                schedulers[i].advance_to(bound);
                while (const auto due = schedulers[i].pop_due()) both[i]->run(mis[i], rdps[i], schedulers[i], due->when, false);
                ezy::StateWriter writer;
                both[i]->serialize(writer, 12, rdps[i]);
                states[i] = writer.take();
                next[i] = schedulers[i].next_event_time();
            }
            REQUIRE(states[0] == states[1]);
            REQUIRE(next[0] == next[1]);
        }
        native += jit.jit_stats().native_instructions;
    }
    CHECK(native > 30'000);
}
#endif
