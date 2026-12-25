// COP1 as native code against the interpreter: every operation, over values that round, overflow,
// go denormal or are not numbers, under every FCR31 and Status.FR.
#include <random>

#include "cpu_jit_twin.hpp"

using namespace cpu_jit_test;
using ezy::n64::classify;
using ezy::n64::Kind;

namespace {

constexpr std::uint64_t kBase = kKseg0 + kCode;
constexpr std::uint32_t fp(int fmt, int ft, int fs, int fd, int funct) { return r(0x11, fmt, ft, fs, fd, funct); }
constexpr std::uint32_t bc1(int nd_tf, std::int32_t words) { return i(0x11, 0x08, nd_tf, words); }

struct Random {
    std::mt19937_64 engine;
    unsigned below(unsigned n) { return static_cast<unsigned>(engine() % n); }

    std::uint64_t single() {
        static constexpr std::uint32_t kEdges[] = {0, 0x80000000, 0x3F800000, 0xBF800000, 0x7F7FFFFF, 0x00800000, 0x00000001,
                                                   0x807FFFFF, 0x7F800000, 0xFF800000, 0x7FBFFFFF, 0x7FC00000, 0x4F000000, 0xCF000000};
        if (below(3) == 0) return kEdges[below(std::size(kEdges))];
        if (below(4) == 0) return static_cast<std::uint32_t>(engine());
        // Near 1, so that sums and products mostly stay in range.
        return static_cast<std::uint32_t>((below(2) << 31) | ((120 + below(16)) << 23) | below(1U << 23));
    }
    std::uint64_t dbl() {
        static constexpr std::uint64_t kEdges[] = {0, 0x8000000000000000, 0x3FF0000000000000, 0x7FEFFFFFFFFFFFFF, 0x0010000000000000,
                                                   0x0000000000000001, 0x7FF0000000000000, 0x7FF7FFFFFFFFFFFF, 0x7FF8000000000000,
                                                   0x41DFFFFFFFC00000, 0xC1E0000000000000, 0x36A0000000000000, 0x47EFFFFFF0000000};
        if (below(3) == 0) return kEdges[below(std::size(kEdges))];
        if (below(4) == 0) return engine();
        return (std::uint64_t{below(2)} << 63) | (std::uint64_t{1016 + below(16)} << 52) | (engine() >> 12);
    }
    std::uint32_t instruction() {
        const int ft = static_cast<int>(below(32)), fs = static_cast<int>(below(32)), fd = static_cast<int>(below(32));
        const int gpr = 8 + static_cast<int>(below(8));
        const int offset = static_cast<int>(below(32)) * 8;
        switch (below(12)) {
            case 0: return i(0x31, 28, ft, offset);                       // LWC1
            case 1: return i(0x35, 28, ft, offset);                       // LDC1
            case 2: return i(0x39, 28, ft, offset + 0x400);               // SWC1
            case 3: return i(0x3D, 28, ft, offset + 0x400);               // SDC1
            case 4: {
                static constexpr int kMoves[] = {0, 1, 2, 4, 5};  // MFC1 DMFC1 CFC1 MTC1 DMTC1
                const int move = kMoves[below(5)];
                return fp(move, gpr, move == 2 ? 31 : fs, 0, 0);
            }
            case 5: return fp(0x14, 0, fs, fd, 0x20 + static_cast<int>(below(2)));  // CVT.S.W CVT.D.W
            case 6: return addu(gpr, 8 + static_cast<int>(below(8)), 8 + static_cast<int>(below(8)));
            default: return fp(0x10 + static_cast<int>(below(2)), ft, fs, fd, static_cast<int>(below(64)));
        }
    }
};

}  // namespace

TEST_CASE("CPU JIT native COP1 matches the interpreter on random programs") {
    // The exception handler skips the instruction (k0 = EPC + 4) after clearing FCR31's cause.
    const std::vector<std::uint32_t> handler{mfc0(26, 14), addiu(26, 26, 4), fp(4 + 2, 0, 31, 0, 0), mtc0(26, 14), nop(), nop(), eret()};
    std::uint64_t native = 0, in_place = 0, exits = 0;
    for (unsigned seed = 0; seed < 400; ++seed) {
        CAPTURE(seed);
        Random random{std::mt19937_64{seed}};
        Twin t;
        t.lockstep = true;
        std::vector<std::uint32_t> words;
        for (unsigned n = 0; n < 60; ++n) {
            words.push_back(random.instruction());
            if (random.below(10) == 0) {  // a branch over one instruction, with a COP1 slot
                words.push_back(bc1(static_cast<int>(random.below(4)), 2));
                words.push_back(fp(0x10, static_cast<int>(random.below(32)), static_cast<int>(random.below(32)),
                                   static_cast<int>(random.below(32)), static_cast<int>(random.below(3))));
            }
        }
        const std::uint64_t end = kBase + 4 * words.size();
        words.insert(words.end(), {kStop, kStop, kStop});
        t.program(kCode, words);
        t.program(0x180, handler);
        for (unsigned at = 0; at < 0x100; at += 8) {
            const bool two = random.below(2) != 0;
            const std::uint64_t v = two ? (random.single() << 32) | random.single() : random.dbl();
            t.poke32(kData + at, static_cast<std::uint32_t>(v >> 32));
            t.poke32(kData + at + 4, static_cast<std::uint32_t>(v));
        }
        // Mostly libultra's FCR31 (flush denormals) or 0; now and then anything, enables too.
        const std::uint32_t fcr31 = random.below(3) == 0 ? static_cast<std::uint32_t>(random.engine()) & 0x01000F83
                                                         : (random.below(2) << 24) | random.below(4);
        const std::uint32_t status = Cop0::kCU1 | (random.below(2) ? Cop0::kFR : 0);
        std::array<std::uint64_t, 32> registers;
        for (auto& reg : registers) reg = random.below(2) ? random.single() : random.dbl();
        for (Vr4300* cpu : {&t.ref_cpu, &t.jit_cpu}) {
            for (int reg = 0; reg < 32; ++reg) cpu->cop1().set_fpr_bits(reg, registers[static_cast<std::size_t>(reg)]);
            for (int reg = 8; reg < 16; ++reg) cpu->set_gpr(reg, registers[static_cast<std::size_t>(reg)]);
            cpu->cop1().fcr31_ref() = fcr31;
            cpu->set_gpr(28, kKseg0 + kData);
        }
        t.start(kBase, status);
        // An exception in a branch's slot returns to the slot's end; the last one may pass `end`.
        for (unsigned n = 0; n < 2000 && !(t.jit_cpu.pc() >= end && t.jit_cpu.pc() < end + 12); ++n) t.advance();
        REQUIRE(t.jit_cpu.pc() >= end);
        REQUIRE(t.same());
        native += t.jit.stats().native, in_place += t.jit.stats().in_place, exits += t.jit.stats().exits_before;
    }
    Twin t;
    REQUIRE_NATIVE(t.jit);
    CHECK(native > 2 * in_place);  // the operations the VR4300 lacks are in place
    CHECK(exits > 0);
}

TEST_CASE("CPU JIT without CU1 leaves COP1 to the interpreter, before it") {
    for (const std::uint32_t word : {fp(0x10, 2, 1, 3, 0), i(0x31, 28, 4, 0), fp(4, 8, 5, 0, 0), bc1(0, 1)}) {
        CAPTURE(word);
        Twin t;
        t.lockstep = true;
        t.program(kCode, {addiu(8, 0, 1), word, nop(), kStop});
        t.program(0x180, {kStop});
        t.start(kBase, 0);
        t.run_until_pc(kVector);
        CHECK(t.same());
        CHECK(t.jit_cpu.gpr(8) == 1);
        REQUIRE_NATIVE(t.jit);
        CHECK(t.jit.stats().exits_before == 1);
    }
}

TEST_CASE("CPU JIT compiles a COP1 move again for the other Status.FR") {
    Twin t;
    t.lockstep = true;
    t.program(kCode, {fp(4, 8, 5, 0, 0), i(0x35, 28, 7, 0), kStop});  // MTC1 to an odd register, LDC1 too
    for (const std::uint32_t fr : {0U, static_cast<std::uint32_t>(Cop0::kFR), 0U}) {
        for (Vr4300* cpu : {&t.ref_cpu, &t.jit_cpu}) cpu->set_gpr(8, 0x1234), cpu->set_gpr(28, kKseg0 + kData);
        t.start(kBase, Cop0::kCU1 | fr);
        t.run_until_pc(kBase + 8);
        CHECK(t.same());
    }
    REQUIRE_NATIVE(t.jit);
    CHECK(t.jit.stats().native == 6);
}

TEST_CASE("CPU JIT classifies COP1 as native but for CTC1 and what the VR4300 leaves out") {
    for (const std::uint32_t w : {fp(0x10, 1, 2, 3, 0), fp(0x11, 1, 2, 3, 2), fp(0x10, 0, 2, 3, 6), fp(0x11, 0, 2, 3, 0x20),
                                  fp(0x10, 0, 2, 3, 0x0D), fp(0x10, 1, 2, 0, 0x3C), fp(0x14, 0, 2, 3, 0x20), fp(0, 8, 2, 0, 0),
                                  bc1(0, 2), bc1(3, 2), i(0x31, 28, 4, 0), i(0x3D, 28, 4, 0)}) {
        CAPTURE(w);
        CHECK(classify(w, true) == Kind::Native);
    }
    for (const std::uint32_t w : {fp(6, 8, 31, 0, 0), fp(0x10, 0, 2, 3, 0x20), fp(0x10, 0, 2, 3, 0x08), fp(0x15, 0, 2, 3, 0x20),
                                  fp(3, 8, 2, 0, 0)}) {
        CAPTURE(w);
        CHECK(classify(w, true) == Kind::InPlace);
    }
    CHECK(classify(fp(1, 8, 2, 0, 0), false) == Kind::InPlace);  // DMFC1
}
