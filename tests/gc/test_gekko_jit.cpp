#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <random>
#include <vector>

#include "disc_builder.hpp"
#include "common/float_bits.hpp"
#include "gc/gamecube.hpp"
#include "gc/gekko/gekko_jit.hpp"
#include "ppc_asm.hpp"

using namespace ezy::gc;
using namespace ppc;

namespace {

TempImage polling_disc(const char* name) {
    DiscBuilder builder;
    const std::array code{lis(13, 0x8000), ori(13, 13, 0x3800), lwz(0, 0, 13),
                          d_form(10, 0, 0, 0), bc(12, 2, -8), li(3, 1), b(0)};
    std::uint32_t at = DiscBuilder::kDolOffset + 0x100;
    for (const auto word : code) {
        builder.put32(at, word);
        at += 4;
    }
    return builder.write(name);
}

}  // namespace

TEST_CASE("Gekko JIT integer blocks match the interpreter for taken and untaken branches") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    constexpr std::uint32_t start = 0x3000;
    const std::array code{addi(0, 0, -7), mulli(6, 0, -3), xoris(6, 6, 0x2345),
                          rlwinm(7, 6, 23, 17, 8, true), subf(8, 6, 7, false, true),
                          d_form(11, 0, 0, -7), bc(8, 2, -8, true)};
    std::uint32_t at = start;
    for (const auto word : code) {
        ram.write32(at, word);
        at += 4;
    }

    for (const std::uint32_t count : {1u, 2u}) {
        Gekko reference(ram);
        reference.set_pc(start);
        reference.set_ctr(count);
        reference.set_cr(0x12345678u);
        reference.set_xer(Gekko::kXerSo | Gekko::kXerCa);
        Gekko cpu(ram);
        cpu.state() = reference.state();
        for (std::size_t i = 0; i < code.size(); ++i) reference.step();

        REQUIRE(jit.run(cpu, 16) == code.size());
        CHECK(cpu.state().gpr == reference.state().gpr);
        CHECK(cpu.pc() == reference.pc());
        CHECK(cpu.state().npc == reference.state().npc);
        CHECK(cpu.cr() == reference.cr());
        CHECK(cpu.xer() == reference.xer());
        CHECK(cpu.ctr() == reference.ctr());
        CHECK(cpu.lr() == reference.lr());
    }
}

TEST_CASE("Gekko carries, CR logic and variable shifts agree with the interpreter") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    for (auto op : {addic_(3, 3, -1), subfic(3, 3, 1), addic(3, 3, 1)}) {
        const std::array code{op, slw(4, 3, 6), srw(5, 3, 6), cror(2, 1, 2), crxor(8, 8, 2),
                              x_form(19, 31, 1, 0, 257), b(4)};
        for (unsigned i = 0; i < code.size(); ++i) ram.write32(0x3000 + 4 * i, code[i]);
        for (auto n : {0u, 1u, 31u, 32u, 63u, 64u, 0xFFFFFFFFu}) {
            Gekko cpu(ram), ref(ram);
            cpu.set_pc(0x3000);
            cpu.set_cr(0xA56789AB);
            cpu.set_xer(Gekko::kXerSo | Gekko::kXerCa);
            cpu.set_gpr(3, n);
            cpu.set_gpr(6, n);
            ref.state() = cpu.state();
            for (unsigned i = 0; i < code.size(); ++i) ref.step();
            REQUIRE(jit.run(cpu, 16) == code.size());
            CHECK(cpu.state().gpr == ref.state().gpr);
            CHECK(cpu.cr() == ref.cr());
            CHECK(cpu.xer() == ref.xer());
            CHECK(cpu.pc() == ref.pc());
        }
    }
}

TEST_CASE("Gekko hot dispatch distinguishes colliding PCs and self-modified code") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    for (unsigned i = 0; i < 6; ++i) {
        const auto at = 0x3000u + (i % 2) * 0x40000u;
        cpu.set_pc(at);
        ram.write32(at, li(4, static_cast<int>(i)));
        ram.write32(at + 4, b(4));
        REQUIRE(jit.run(cpu, 2) == 2);
        CHECK(cpu.gpr(4) == i);
        CHECK(cpu.pc() == at + 8);
    }
}

TEST_CASE("hot Gekko blocks validate the last instruction at every short length and the RAM boundary") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    for (unsigned n = 2; n <= 10; ++n) {
        for (const auto at : {0x7000u + n * 128u, Memory::kMem1Size - n * 4u}) {
            for (unsigned i = 0; i + 1 < n; ++i) ram.write32(at + i * 4, li(3, 7));
            const auto branch = at + 4 * (n - 1);
            for (int delta : {-4, -8, 0}) {
                ram.write32(branch, b(delta));
                cpu.set_pc(at);
                REQUIRE(jit.run(cpu, n) == n);
                CHECK(cpu.pc() == branch + delta);
            }
        }
    }
}

TEST_CASE("Gekko JIT checks live instruction bytes, its cycle limit and pending interrupts") {
    if (!GekkoJit::available()) return;
    Memory ram;
    Gekko cpu(ram);
    GekkoJit jit(ram.mem1());
    constexpr std::uint32_t start = 0x3000;
    ram.write32(start, li(3, 4));
    ram.write32(start + 4, addi(3, 3, 5));
    ram.write32(start + 8, bl(8));
    cpu.set_pc(start);

    CHECK(jit.run(cpu, 2) == 0);
    CHECK(cpu.pc() == start);
    cpu.set_msr(Gekko::kMsrEe);
    cpu.set_external_interrupt(true);
    CHECK(jit.run(cpu, 16) == 0);
    CHECK(cpu.pc() == start);
    cpu.set_external_interrupt(false);
    REQUIRE(jit.run(cpu, 3) == 3);
    CHECK(cpu.gpr(3) == 9);
    CHECK(cpu.pc() == start + 16);
    CHECK(cpu.lr() == start + 12);

    ram.mem1()[start + 7] = 11;  // The immediate in the cached addi.
    cpu.set_pc(start);
    REQUIRE(jit.run(cpu, 3) == 3);
    CHECK(cpu.gpr(3) == 15);

    cpu.set_spr(spr::kIbat0u, 0x80001FFFu);
    cpu.set_spr(spr::kIbat0l, 0x00000002u);
    cpu.set_msr(Gekko::kMsrIr);
    cpu.set_pc(0x80000000u + start);
    REQUIRE(jit.run(cpu, 3) == 3);
    CHECK(cpu.pc() == 0x80000000u + start + 16);
    CHECK(cpu.lr() == 0x80000000u + start + 12);
}

TEST_CASE("GameCube JIT and interpreter retire the same field and preserve the PC trace") {
    if (!GekkoJit::available()) return;
    DiscBuilder builder;
    // Keep the startup stores and give the compiler a repeated three-word loop.
    builder.put32(DiscBuilder::kDolOffset + 0x100 + 24, b(-8));
    const auto image = builder.write("gekko_jit");
    auto reference = GameCube::create(image);
    auto candidate = GameCube::create(image);
    REQUIRE(reference != nullptr);
    REQUIRE(candidate != nullptr);
    REQUIRE(candidate->set_cpu_jit(true));
    reference->set_pc_trace(8);
    candidate->set_pc_trace(8);

    reference->run_field();
    candidate->run_field();

    CHECK(candidate->jit_instructions() > 1'000'000);
    CHECK(candidate->cycles() == reference->cycles());
    CHECK(candidate->stats().fields == reference->stats().fields);
    CHECK(candidate->stats().interrupts == reference->stats().interrupts);
    CHECK(candidate->stats().instructions == reference->stats().instructions);
    CHECK(candidate->cpu().state().tb == reference->cpu().state().tb);
    CHECK(candidate->cpu().state().dec == reference->cpu().state().dec);
    CHECK(candidate->cpu().pc() == reference->cpu().pc());
    CHECK(candidate->recent_pcs() == reference->recent_pcs());
    CHECK(candidate->memory().read32(0x1800) == reference->memory().read32(0x1800));
}

TEST_CASE("GameCube idle skip keeps field boundaries, visible CPU state and the PC trace") {
    const auto image = polling_disc("gekko_idle_field");
    auto reference = GameCube::create(image);
    auto candidate = GameCube::create(image);
    REQUIRE(reference != nullptr);
    REQUIRE(candidate != nullptr);
    candidate->set_idle_skip(true);
    reference->set_pc_trace(11);
    candidate->set_pc_trace(11);
    reference->run_field();
    candidate->run_field();

    CHECK(candidate->idle_instructions() > 1'000'000);
    CHECK(candidate->cycles() == reference->cycles());
    CHECK(candidate->stats().fields == 1);
    CHECK(candidate->stats().instructions == reference->stats().instructions);
    CHECK(candidate->cpu().state().gpr == reference->cpu().state().gpr);
    CHECK(candidate->cpu().state().tb == reference->cpu().state().tb);
    CHECK(candidate->cpu().state().dec == reference->cpu().state().dec);
    CHECK(candidate->cpu().pc() == reference->cpu().pc());
    CHECK(candidate->cpu().state().npc == reference->cpu().state().npc);
    CHECK(candidate->cpu().cr() == reference->cpu().cr());
    CHECK(candidate->recent_pcs() == reference->recent_pcs());
}

TEST_CASE("GameCube idle skip stops at the decrementer interrupt") {
    const auto image = polling_disc("gekko_idle_dec");
    auto reference = GameCube::create(image);
    auto candidate = GameCube::create(image);
    REQUIRE(reference != nullptr);
    REQUIRE(candidate != nullptr);
    candidate->set_idle_skip(true);
    for (auto* game : {reference.get(), candidate.get()}) {
        game->set_pc_trace(11);
        auto& cpu = game->cpu();
        cpu.set_msr(cpu.msr() | Gekko::kMsrEe);
        cpu.set_spr(spr::kDec, 9);
        game->memory().write32(0x900, 0x04000000u);  // Stop after taking the interrupt.
        CHECK_THROWS_AS(game->run_field(), GekkoError);
    }

    CHECK(candidate->idle_instructions() > 0);
    CHECK(candidate->cpu().pc() == 0x900u);
    CHECK(candidate->cpu().pc() == reference->cpu().pc());
    CHECK(candidate->cpu().state().srr0 == reference->cpu().state().srr0);
    CHECK(candidate->cycles() == reference->cycles());
    CHECK(candidate->stats().instructions == reference->stats().instructions);
    CHECK(candidate->recent_pcs() == reference->recent_pcs());
}

TEST_CASE("Gekko JIT handles MEM1, stops before IO and observes changed BATs") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    cpu.set_msr(Gekko::kMsrDr);
    cpu.set_spr(spr::kDbat0u, 0x800001FFu);
    cpu.set_spr(spr::kDbat0l, 2);
    cpu.set_gpr(4, 0x80004000);
    cpu.set_pc(0x3000);
    ram.write32(0x4000, 0xABCDEF12);
    ram.write32(0x3000, lwz(5, 0, 4));
    ram.write32(0x3004, lhz(6, 2, 4));
    ram.write32(0x3008, lbz(7, 1, 4));
    ram.write32(0x300C, stw(5, 4, 4));
    REQUIRE(jit.run(cpu, 4) == 4);
    CHECK(cpu.gpr(5) == 0xABCDEF12);
    CHECK(cpu.gpr(6) == 0xEF12);
    CHECK(cpu.gpr(7) == 0xCD);
    CHECK(ram.read32(0x4004) == 0xABCDEF12);
    CHECK(cpu.pc() == 0x3010);
    cpu.set_pc(0x3000);
    cpu.set_spr(spr::kDbat0l, 1);
    CHECK(jit.run(cpu, 4) == 0);
    cpu.set_spr(spr::kDbat0l, 2);
    cpu.set_gpr(4, 0x81000000); // Just outside the 16 MiB mapping.
    CHECK(jit.run(cpu, 4) == 0);
    cpu.set_gpr(4, 0xCC000000);
    CHECK(jit.run(cpu, 4) == 0);
    CHECK(cpu.pc() == 0x3000);
    ram.write32(0x3000, li(5, 7));
    REQUIRE(jit.run(cpu, 4) == 1);
    CHECK(cpu.gpr(5) == 7);
    CHECK(cpu.pc() == 0x3004);
    CHECK(cpu.state().npc == cpu.pc());
}

TEST_CASE("Gekko JIT uses the old LR for linked returns and branches through CTR") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    cpu.set_pc(0x3000);
    ram.write32(0x3000, li(3, 0x4003));
    ram.write32(0x3004, mtspr(spr::kLr, 3));
    ram.write32(0x3008, bclr(20, 0, true));
    REQUIRE(jit.run(cpu, 3) == 3);
    CHECK(cpu.pc() == 0x4000);
    CHECK(cpu.lr() == 0x300C);
    ram.write32(0x4000, mfspr(4, spr::kLr));
    ram.write32(0x4004, mtspr(spr::kCtr, 4));
    ram.write32(0x4008, bctr());
    REQUIRE(jit.run(cpu, 3) == 3);
    CHECK(cpu.pc() == 0x300C);
    CHECK(cpu.ctr() == 0x300C);
}

TEST_CASE("Gekko JIT scalar and paired operations match both lanes and FPSCR bit for bit") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    const std::array code{fneg(3, 1), fadd(4, 1, 2, true), fmuls(5, 3, 2), ps_add(6, 1, 2),
                          ps_sub(7, 6, 2), ps_mul(8, 7, 2), ps_madd(9, 8, 7, 1),
                          ps_neg(10, 9), ps_merge10(10, 10, 10), fmr(11, 10), b(8)};
    std::uint32_t at = 0x3000;
    for (auto word : code) {
        ram.write32(at, word);
        at += 4;
    }
    for (unsigned rn = 0; rn < 4; ++rn) {
        for (double x : {1.00000001, -0.0, 1.0e38, std::bit_cast<double>(0x7FF0000000000123ull)}) {
            Gekko cpu(ram), ref(ram);
            cpu.set_pc(0x3000);
            cpu.set_fpscr(rn);
            cpu.set_ps(1, x, -2.5);
            cpu.set_ps(2, 3.125, 4.75);
            cpu.set_ps(3, 0.0, 17.0);
            CHECK(jit.run(cpu, 16) == 0);
            CHECK(cpu.pc() == 0x3000);
            cpu.set_msr(Gekko::kMsrFp);
            ref.state() = cpu.state();
            for (std::size_t i = 0; i < code.size(); ++i) ref.step();
            REQUIRE(jit.run(cpu, 16) == code.size());
            CHECK(cpu.pc() == ref.pc());
            CHECK(cpu.cr() == ref.cr());
            CHECK(cpu.state().fpscr == ref.state().fpscr);
            for (int i = 1; i <= 11; ++i) {
                CHECK(std::bit_cast<std::uint64_t>(cpu.ps0(i)) == std::bit_cast<std::uint64_t>(ref.ps0(i)));
                CHECK(std::bit_cast<std::uint64_t>(cpu.ps1(i)) == std::bit_cast<std::uint64_t>(ref.ps1(i)));
            }
        }
    }
}

TEST_CASE("GameCube chains native blocks without crossing the next field or losing idle detection") {
    if (!GekkoJit::available()) return;
    const auto image = polling_disc("gekko_chain_idle");
    auto cpu = GameCube::create(image);
    auto ref = GameCube::create(image);
    REQUIRE(cpu != nullptr);
    REQUIRE(ref != nullptr);
    REQUIRE(cpu->set_cpu_jit(true));
    cpu->set_idle_skip(true);
    ref->set_idle_skip(true);
    cpu->run_field();
    ref->run_field();
    CHECK(cpu->idle_instructions() > 1'000'000);
    CHECK(cpu->cycles() == ref->cycles());
    CHECK(cpu->cpu().pc() == ref->cpu().pc());
    CHECK(cpu->cpu().state().tb == ref->cpu().state().tb);
    CHECK(cpu->cpu().state().dec == ref->cpu().state().dec);
    CHECK(cpu->stats().interrupts == ref->stats().interrupts);
}

TEST_CASE("Gekko JIT keeps non-polling three-instruction loops hot up to a deadline") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    cpu.set_pc(0x3000);
    ram.write32(0x3000, addi(4, 4, 1));
    ram.write32(0x3004, addi(5, 5, 2));
    ram.write32(0x3008, b(-8));
    while (!jit.ready(0x3000)) {}
    std::uint32_t last = 0;
    CHECK(jit.run_chain(cpu, 1, last) == 0);
    CHECK(jit.ready(0x3000));
    CHECK(jit.run_chain(cpu, 2, last) == 0);
    CHECK(jit.ready(0x3000));
    REQUIRE(jit.run_chain(cpu, 31, last) == 30);
    CHECK(cpu.pc() == 0x3000);
    CHECK(last == 0x3008);
    CHECK(cpu.gpr(4) == 10);
    CHECK(cpu.gpr(5) == 20);
}

TEST_CASE("cache maintenance chains stop at the deadline, CTR zero or a changed instruction") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    cpu.set_pc(0x3000);
    ram.write32(0x3000, 0x7C0018AC); // dcbf 0,r3
    ram.write32(0x3004, addi(3, 3, 32));
    ram.write32(0x3008, bc(16, 0, -8));
    auto& s = cpu.state();
    s.ctr = 11;
    s.gpr[3] = 0xFFFFFFE0u;
    while (!jit.ready(0x3000)) {}
    std::uint32_t last = 0;
    CHECK(jit.run_chain(cpu, 17, last) == 15);
    CHECK(s.ctr == 6);
    CHECK(s.gpr[3] == 128);
    CHECK(s.pc == 0x3000);
    CHECK(last == 0x3008);
    CHECK(jit.run_chain(cpu, 100, last) == 18);
    CHECK(s.ctr == 0);
    CHECK(s.gpr[3] == 320);
    CHECK(s.pc == 0x300C);
    CHECK(s.npc == s.pc);
    cpu.set_pc(0x3000);
    ram.write32(0x3004, addi(3, 3, 1));
    CHECK(jit.run_chain(cpu, 6, last) == 6);
    CHECK(s.ctr == 0xFFFFFFFEu);
    CHECK(s.gpr[3] == 322);
}

namespace {
void map_link_ram(Gekko& cpu) {
    cpu.set_msr(Gekko::kMsrIr | Gekko::kMsrDr);
    cpu.set_spr(spr::kIbat0u, 0x800001FFu);
    cpu.set_spr(spr::kIbat0l, 2);
    cpu.set_spr(spr::kDbat0u, 0x800001FFu);
    cpu.set_spr(spr::kDbat0l, 2);
}
}  // namespace

TEST_CASE("relative Gekko links preserve the full branch range and the address of the branch") {
    if (!GekkoJit::available()) return;
    Memory ram;
    Gekko cpu(ram);
    GekkoJit jit(ram.mem1());
    constexpr std::uint32_t start = 0x3000;
    ram.write32(start, li(3, 42));
    for (const auto delta : {0x01FFFFFCu, 0xFE000000u, 0xFFFFFFFCu, 0u}) {
        ram.write32(start + 4, 0x48000001u | (delta & 0x03FFFFFCu)); // bl
        cpu.set_pc(start);
        REQUIRE(jit.run(cpu, 2) == 2);
        CHECK(cpu.state().lr == start + 8);
        CHECK(cpu.pc() == start + 4 + delta);
        CHECK(cpu.state().npc == cpu.pc());
    }
}

TEST_CASE("Gekko links never run code that a store, a notified write or recheck_code() has replaced") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1(), 1, true);
    ram.set_mem1_writes(jit.writes());
    Gekko cpu(ram);
    map_link_ram(cpu);
    cpu.set_msr(cpu.msr() | Gekko::kMsrFp);
    cpu.set_spr(spr::kHid2, Gekko::kHid2Lsqe);
    constexpr auto writer = 0x80003000u, dest = 0x80005000u;
    ram.write32(0x3000, psq_st(1, 0, 4, 0, 0));
    ram.write32(0x3004, b(0x1FFC));
    ram.write32(0x5000, li(3, 1));
    ram.write32(0x5004, b(-0x2004));
    cpu.set_pc(writer);
    cpu.set_gpr(4, 0x80006000);
    while (!jit.ready(writer)) {}
    while (!jit.ready(dest)) {}
    std::uint32_t last = 0;
    REQUIRE(jit.run_chain(cpu, 12, last) == 12);
#if defined(_WIN64)
    CHECK(jit.entries() < 6);  // six blocks: the later ones were reached by links
#endif
    CHECK(cpu.gpr(3) == 1);
    cpu.set_gpr(4, dest - 4);
    cpu.set_ps(1, 1.0, static_cast<double>(std::bit_cast<float>(li(3, 42))));
    // A store to compiled code is the interpreter's.
    REQUIRE(jit.run_chain(cpu, 4, last) == 0);
    cpu.step();
    while (!jit.ready(cpu.pc())) {}
    REQUIRE(jit.run_chain(cpu, 3, last) == 3);
    CHECK(ram.read32(0x5000) == li(3, 42));
    CHECK(cpu.gpr(3) == 42);
    CHECK(last == dest + 4);
    cpu.set_gpr(4, 0x80006000);
    ram.write32(0x5000, li(3, 7));
    REQUIRE(jit.run_chain(cpu, 4, last) == 4);
    CHECK(cpu.gpr(3) == 7);
    ram.mem1()[0x5003] = 9;
    jit.recheck_code();
    REQUIRE(jit.run_chain(cpu, 4, last) == 4);
    CHECK(cpu.gpr(3) == 9);
}

TEST_CASE("Gekko partial GX stores respect BAT permissions, reset and burst boundaries") {
    if (!GekkoJit::available()) return;
    Memory ram;
    Pi pi;
    GxFifo fifo(pi, ram.mem1());
    ram.set_write_gather_pipe(&fifo);
    GekkoJit jit(ram.mem1(), 1, true);
    ram.set_mem1_writes(jit.writes());
    fifo.set_mem1_writes(jit.writes());
    Gekko cpu(ram);
    map_link_ram(cpu);
    cpu.set_spr(spr::kDbat1u, 0xC0001FFFu);
    cpu.set_spr(spr::kDbat1l, 0x29);
    cpu.set_gpr(3, 0x12345678);
    cpu.set_gpr(4, 0xCC010000);
    ram.write32(0x3000, stw(3, -32768, 4));
    ram.write32(0x3004, b(-4));
    ram.write32(0x3010, stb(3, -32768, 4));
    ram.write32(0x3014, b(-4));
    std::uint32_t last = 0;
    cpu.set_pc(0x80003000);
    CHECK(jit.run_chain(cpu, 2, last) == 0);
    CHECK(jit.partial_stores() == 0);
    cpu.set_spr(spr::kDbat1l, 0x2A);
    // The block goes on after a store that fits.
    REQUIRE(jit.run_chain(cpu, 2, last) == 2);
    CHECK(last == 0x80003004);
    CHECK(cpu.pc() == 0x80003000);
    CHECK_FALSE(jit.interpret_next());
    fifo.reset_pipe();
    pi.set_fifo_write_pointer(0x5000);
    fifo.write(std::array<std::uint8_t, 27>{});
    cpu.set_pc(0x80003000);
    REQUIRE(jit.run_chain(cpu, 2, last) == 2);
    cpu.set_pc(0x80003010);
    CHECK(fifo.counters().fifo_bytes == 0);
    CHECK(jit.run_chain(cpu, 2, last) == 2);
    CHECK(fifo.counters().fifo_bytes == 32);
    CHECK(ram.read32(0x501B) == 0x12345678);
    CHECK(ram.read8(0x501F) == 0x78);
    fifo.write(std::array<std::uint8_t, 29>{});
    cpu.set_pc(0x80003000);
    CHECK(jit.run_chain(cpu, 2, last) == 2);
    CHECK(fifo.counters().fifo_bytes == 64);
    CHECK(ram.read8(0x503F) == 0x56);
    cpu.set_pc(0x80003010);
    REQUIRE(jit.run_chain(cpu, 2, last) == 2);
    fifo.write(std::array<std::uint8_t, 30>{});
    CHECK(ram.read16(0x5040) == 0x7878);
    CHECK(jit.partial_stores() == 3);

    // Two stores fit, the third completes a burst and is the first of the next.
    ram.write32(0x3020, stb(3, -32768, 4));
    ram.write32(0x3024, stw(3, -32768, 4));
    ram.write32(0x3028, stw(3, -32768, 4));
    ram.write32(0x302C, b(4));
    fifo.write(std::array<std::uint8_t, 23>{});
    cpu.set_pc(0x80003020);
    REQUIRE(jit.run_chain(cpu, 4, last) == 4);
    CHECK_FALSE(jit.interpret_next());
    CHECK(cpu.pc() == 0x80003030);
    CHECK(last == 0x8000302C);
    CHECK(jit.partial_stores() == 5);
    CHECK(fifo.counters().fifo_bytes == 128);
    CHECK(ram.read8(0x5077) == 0x78);
    CHECK(ram.read32(0x5078) == 0x12345678);
    CHECK(ram.read32(0x507C) == 0x12345678);

    // With an update it is the interpreter's.
    ram.write32(0x3040, stwu(3, -32768, 4));
    fifo.write(std::array<std::uint8_t, 28>{});
    cpu.set_pc(0x80003040);
    CHECK(jit.run_chain(cpu, 4, last) == 0);
    CHECK(jit.interpret_next());
    CHECK(cpu.gpr(4) == 0xCC010000);
}

TEST_CASE("a native store that completes a burst stops for its interrupt or error at the exact PC") {
    if (!GekkoJit::available()) return;
    struct Pipe final : WriteGatherPipe {
        Gekko* cpu = nullptr;
        ezy::jit::GatherBuffer buffer_;
        int writes = 0;
        bool fail = false;
        void write(std::span<const std::uint8_t> bytes) override {
            ++writes;
            CHECK(bytes.size() == 4);
            CHECK(bytes[3] == 0x78);
            if (fail) throw BusError("the device failed", 0x0C008000);
            buffer_.count = 0;
            cpu->set_external_interrupt(true);
        }
        ezy::jit::GatherBuffer* buffer() noexcept override { return &buffer_; }
    } pipe;
    Memory ram;
    ram.set_write_gather_pipe(&pipe);
    GekkoJit jit(ram.mem1(), 1, true);
    ram.set_mem1_writes(jit.writes());
    Gekko cpu(ram);
    pipe.cpu = &cpu;
    map_link_ram(cpu);
    cpu.set_spr(spr::kDbat1u, 0xC0001FFFu);
    cpu.set_spr(spr::kDbat1l, 0x2A);
    cpu.set_gpr(3, 0x12345678);
    cpu.set_gpr(4, 0xCC010000);
    ram.write32(0x3000, addi(5, 5, 1));
    ram.write32(0x3004, stw(3, -32768, 4));
    ram.write32(0x3008, addi(5, 5, 1));
    ram.write32(0x300C, b(-12));
    std::uint32_t last = 0;
    // Interrupts off: the chain goes on.
    pipe.buffer_.count = 28;
    cpu.set_pc(0x80003000);
    REQUIRE(jit.run_chain(cpu, 4, last) == 4);
    CHECK(pipe.writes == 1);
    CHECK(cpu.gpr(5) == 2);
    // On: it stops right after the store.
    cpu.set_external_interrupt(false);
    cpu.set_msr(cpu.msr() | Gekko::kMsrEe);
    pipe.buffer_.count = 28;
    REQUIRE(jit.run_chain(cpu, 40, last) == 2);
    CHECK(pipe.writes == 2);
    CHECK(cpu.pc() == 0x80003008);
    CHECK(last == 0x80003004);
    CHECK(cpu.gpr(5) == 3);
    // An error leaves the store undone and reaches the caller.
    cpu.set_external_interrupt(false);
    cpu.set_pc(0x80003000);
    pipe.buffer_.count = 28;
    pipe.fail = true;
    REQUIRE(jit.run_chain(cpu, 40, last) == 1);
    CHECK(pipe.writes == 3);
    CHECK(cpu.pc() == 0x80003004);
    CHECK_THROWS_AS(jit.check(cpu), BusError);
    CHECK_NOTHROW(jit.check(cpu));
}

TEST_CASE("Gekko JIT locked cache accesses, quantized values and dcbz match the interpreter") {
    if (!GekkoJit::available()) return;
    const std::array code{
        dcbz(0, 6), dcbz_l(0, 7), dcbz(8, 9),
        psq_st(1, 0, 4, 0, 5), psq_st(2, 9, 4, 1, 5), psq_stu(3, 17, 4, 0, 5), stfs(1, 8, 7), stfd(2, 16, 7),
        stw(10, 24, 7), stb(10, 29, 7), sth(10, 30, 7), stwu(10, 36, 7),
        psq_l(4, 0, 4, 0, 5), psq_l(5, 3, 4, 1, 5), psq_lu(6, 1, 4, 0, 5), lfs(7, -28, 7), lfd(8, -20, 7),
        lwz(11, -12, 7), lbz(12, -7, 7), lha(13, -6, 7), lhz(14, 0, 7), b(4)};
    std::mt19937 random(9);
    int whole = 0;
    for (int round = 0; round < 3000; ++round) {
        static Memory ram, ref_ram;
        static GekkoJit jit(ram.mem1(), 1, true);
        ram.set_mem1_writes(jit.writes());
        Gekko cpu(ram), ref(ref_ram);
        for (unsigned i = 0; i < code.size(); ++i) {
            ram.write32(0x3000 + 4 * i, code[i]);
            ref_ram.write32(0x3000 + 4 * i, code[i]);
        }
        map_link_ram(cpu);
        cpu.set_msr(cpu.msr() | Gekko::kMsrFp);
        cpu.set_fastmem(ram.mem1());
        cpu.set_spr(spr::kHid0, Gekko::kHid0Dce);
        cpu.set_spr(spr::kHid2, Gekko::kHid2Lsqe | (round % 16 ? Gekko::kHid2Lce : 0u));
        ref.set_spr(spr::kHid2, Gekko::kHid2Lsqe | (round % 16 ? Gekko::kHid2Lce : 0u));
        cpu.set_spr(spr::kDbat0u + 6, 0xE00001FEu);
        cpu.set_spr(spr::kDbat0u + 7, 0xE0000002u);
        const auto type = std::array{4u, 5u, 6u, 7u, 0u}[random() % 5];
        cpu.set_gqr(5, type | (random() % 64) << 8 | type << 16 | (random() % 64) << 24);
        const auto place = [&] { return (random() % 2 ? 0xE0000000u : 0x80008000u) + (random() % 0x1F0) * 8; };
        cpu.set_gpr(4, place() + random() % 8);
        cpu.set_gpr(6, 0x80004000u + random() % 0x1000);
        cpu.set_gpr(7, 0xE0000000u + (random() % 0x1F0) * 32);
        cpu.set_gpr(8, place());
        cpu.set_gpr(9, random() % 256);
        cpu.set_gpr(10, random());
        const auto value = [&]() -> double {
            const auto bits = std::uint64_t{random()} << 32 | random();
            switch (random() % 4) {
                case 0: return std::bit_cast<double>(bits);
                case 1: return static_cast<double>(static_cast<std::int32_t>(random()) >> (random() % 32));
                case 2: return std::ldexp(static_cast<double>(static_cast<std::int32_t>(random())), -static_cast<int>(random() % 40));
                default: return std::bit_cast<double>(std::array{0x7FF0000000000000u, 0xFFF0000000000000u, 0x7FF8000000000000u,
                                                                 0x8000000000000000u, 0x7FF0000000000001u}[random() % 5]);
            }
        };
        for (int i = 1; i < 4; ++i) cpu.set_ps(i, value(), value());
        cpu.set_pc(0x80003000);
        ref.state() = cpu.state();
        std::uint32_t last = 0;
        const auto count = jit.run_chain(cpu, code.size(), last);
        whole += count == code.size();
        for (std::uint32_t i = 0; i < count; ++i) ref.step();
        REQUIRE(cpu.pc() == ref.pc());
        REQUIRE(std::memcmp(&cpu.state().fpr, &ref.state().fpr, sizeof(cpu.state().fpr)) == 0);
        REQUIRE(cpu.state().gpr == ref.state().gpr);
        if (round % 16) REQUIRE(std::memcmp(ram.locked_cache(), ref_ram.locked_cache(), 0x4000) == 0);
        REQUIRE(std::ranges::equal(ram.mem1().subspan(0x4000, 0x6000), ref_ram.mem1().subspan(0x4000, 0x6000)));
    }
#if defined(_WIN64)
    CHECK(whole > 1000);
#endif
}

TEST_CASE("Gekko JIT accesses through pages and other BATs match the interpreter") {
    if (!GekkoJit::available()) return;
    const std::array code{
        lwz(10, 0, 4), stw(10, 4, 5), sth(10, 10, 5), stb(10, 13, 5), stwu(10, 16, 6), lbz(11, 3, 4), lha(12, 6, 4),
        lfs(1, 8, 4), lfd(2, 16, 4), stfs(1, 24, 5), stfd(2, 32, 5), psq_l(3, 40, 4, 0, 0), psq_st(3, 48, 5, 0, 0),
        psq_l(4, 56, 4, 0, 5), psq_st(4, 64, 5, 1, 5), lwzu(13, 4, 7), b(4)};
    constexpr std::uint32_t kTable = 0x00200000, kPages = 0x7E000000;
    std::mt19937 random(11);
    int whole = 0, stopped = 0;
    for (int round = 0; round < 2000; ++round) {
        static Memory ram, ref_ram;
        static GekkoJit jit(ram.mem1(), 1, true);
        ram.set_mem1_writes(jit.writes());
        Gekko cpu(ram), ref(ref_ram);
        const auto put = [&](std::uint32_t at, std::uint32_t value) {
            ram.write32(at, value);
            ref_ram.write32(at, value);
        };
        for (unsigned i = 0; i < code.size(); ++i) put(0x3000 + 4 * i, code[i]);
        for (std::uint32_t at = 0x10000; at < 0x12000; at += 4) put(at, random());
        for (std::uint32_t at = kTable; at < kTable + 0x10000; at += 0x40) put(at, 0);
        // Four pages: two that can be written, one that cannot, and none.
        for (std::uint32_t page = 0; page < 3; ++page) {
            const std::uint32_t at = kTable + (((kPages >> 12 & 0xFFFF) + page) << 6 & 0xFFC0);
            put(at, 0x80000000 | (kPages >> 22 & 0x3F));
            put(at + 4, 0x10000 + (page % 2) * 0x1000 + (page == 2 ? 3 : 2));
        }
        map_link_ram(cpu);
        cpu.set_msr(cpu.msr() | Gekko::kMsrFp);
        cpu.set_fastmem(ram.mem1());
        cpu.set_spr(spr::kSdr1, kTable);
        cpu.set_spr(spr::kHid2, Gekko::kHid2Lsqe);
        cpu.set_spr(spr::kDbat1u, 0xC0001FFF);
        cpu.set_spr(spr::kDbat1l, 0x2A);
        cpu.set_gqr(5, 0x04040404 + (random() % 4) * 0x00010001);
        const auto place = [&](unsigned bad) -> std::uint32_t {
            const std::uint32_t at = (random() % 0x3E0) * 4;
            if (random() % 4 == 0) return 0xC0010000 + at;
            const auto page = random() % 40 < bad ? 2 + random() % 2 : random() % 2;
            return kPages + page * 0x1000 + at + (random() % 16 ? 0 : 1 + random() % 3);
        };
        cpu.set_gpr(4, place(2) & ~(round % 4 ? 7u : 0u));
        cpu.set_gpr(5, place(2) & ~(round % 4 ? 7u : 0u));
        cpu.set_gpr(6, place(2));
        cpu.set_gpr(7, place(2));
        cpu.set_fpscr(random() % 4);
        cpu.set_pc(0x80003000);
        ref.state() = cpu.state();
        std::uint32_t last = 0;
        const auto count = jit.run_chain(cpu, code.size(), last);
        (count == code.size() ? whole : stopped)++;
        for (std::uint32_t i = 0; i < count; ++i) ref.step();
        REQUIRE(cpu.pc() == ref.pc());
        REQUIRE(std::memcmp(&cpu.state().fpr, &ref.state().fpr, sizeof(cpu.state().fpr)) == 0);
        REQUIRE(cpu.state().gpr == ref.state().gpr);
        REQUIRE(std::ranges::equal(ram.mem1().subspan(0x10000, 0x2000), ref_ram.mem1().subspan(0x10000, 0x2000)));
    }
#if defined(_WIN64)
    CHECK(whole > 1000);
    CHECK(stopped > 50);
#endif
}

TEST_CASE("Gekko JIT GQR moves and CR field moves match the interpreter") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    std::mt19937 random(3);
    for (int round = 0; round < 200; ++round) {
        const auto field = [&] { return static_cast<int>(random() % 8); };
        const std::uint32_t mask = random() % 256;
        const std::array code{mtspr(spr::kGqr0 + 1 + static_cast<int>(random() % 7), 3), mfspr(5, spr::kGqr0 + 1 + field() % 7),
                              (31u << 26) | (4u << 21) | (mask << 12) | (144u << 1),  // mtcrf
                              (19u << 26) | static_cast<std::uint32_t>(field()) << 23 | static_cast<std::uint32_t>(field()) << 18,  // mcrf
                              mfcr(6), b(4)};
        for (unsigned i = 0; i < code.size(); ++i) ram.write32(0x3000 + 4 * i, code[i]);
        Gekko cpu(ram), ref(ram);
        cpu.set_pc(0x3000);
        for (int i = 3; i < 7; ++i) cpu.set_gpr(i, random());
        for (int i = 0; i < 8; ++i) cpu.set_gqr(i, random());
        cpu.set_cr(random());
        ref.state() = cpu.state();
        for (std::size_t i = 0; i < code.size(); ++i) ref.step();
        REQUIRE(jit.run(cpu, 16) == code.size());
        REQUIRE(cpu.state().gpr == ref.state().gpr);
        REQUIRE(cpu.state().gqr == ref.state().gqr);
        REQUIRE(cpu.cr() == ref.cr());
        // GQR0 decides which blocks can run: that one is the interpreter's.
        ram.write32(0x3000, mtspr(spr::kGqr0, 3));
        cpu.set_pc(0x3000);
        CHECK(jit.run(cpu, 16) == 0);
    }
}

TEST_CASE("Gekko JIT interrupt switches, divisions and the SDK's system call match the interpreter") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1(), 1, true);
    ram.set_mem1_writes(jit.writes());
    const std::array handler{0x7D30FAA6u, 0x612A0008u, 0x7D50FBA6u, 0x4C00012Cu, 0x7C0004ACu, 0x7D30FBA6u, 0x4C000064u};
    for (unsigned i = 0; i < handler.size(); ++i) ram.write32(0xC00 + 4 * i, handler[i]);
    constexpr std::uint32_t kSc = 0x44000002;
    const std::array code{addi(9, 9, 5), kSc, add(11, 9, 10), divw(5, 3, 4, false, true), divwu(6, 3, 4), x_form(31, 8, 0, 0, 146),
                          addi(12, 12, 1), b(-28)};
    for (unsigned i = 0; i < code.size(); ++i) ram.write32(0x3000 + 4 * i, code[i]);
    std::mt19937 random(11);
    const auto value = [&] { return std::array{0u, 1u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, random(), random() % 100}[random() % 7]; };
    for (int round = 0; round < 2000; ++round) {
        Gekko cpu(ram), ref(ram);
        map_link_ram(cpu);
        cpu.set_pc(0x80003000);
        for (int i = 3; i < 13; ++i) cpu.set_gpr(i, value());
        cpu.set_spr(spr::kHid0, 0x0011C464);
        // One in four switches something else, and is left to the interpreter.
        cpu.set_gpr(8, cpu.msr() ^ (round & 1 ? Gekko::kMsrEe : 0u) ^ (round % 4 == 3 ? Gekko::kMsrFp : 0u));
        cpu.set_external_interrupt(round % 5 == 0);
        ref.state() = cpu.state();
        std::uint32_t last = 0;
        const auto limit = 20 + random() % 300;
        const auto count = jit.run_chain(cpu, limit, last);
        REQUIRE(count <= limit);
        for (std::uint32_t i = 0; i < count; ++i) ref.step();
        REQUIRE(cpu.pc() == ref.pc());
        REQUIRE(cpu.msr() == ref.msr());
        REQUIRE(cpu.state().gpr == ref.state().gpr);
        REQUIRE(cpu.cr() == ref.cr());
        REQUIRE(cpu.state().srr0 == ref.state().srr0);
        REQUIRE(cpu.state().srr1 == ref.state().srr1);
        REQUIRE(cpu.state().hid0 == ref.state().hid0);
#if defined(_WIN64)
        if (round % 20 == 1 && limit > 200) CHECK(count > 100);
#endif
    }
    // Another handler is run, not skipped.
    ram.write32(0xC04, 0x612A0009);
    Gekko cpu(ram);
    map_link_ram(cpu);
    cpu.set_pc(0x80003000);
    std::uint32_t last = 0;
    CHECK(jit.run_chain(cpu, 200, last) == 1);
    CHECK(cpu.pc() == 0x80003004);
}

TEST_CASE("Gekko JIT extended additions and algebraic shifts match the interpreter") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    const std::array code{addc(5, 3, 4, false, true), adde(6, 3, 4), subfe(7, 3, 4, false, true), xo_form(8, 3, 0, 202, false, false),
                          xo_form(9, 4, 0, 200, false, true), adde(3, 3, 3, false, true), sraw(10, 4, 11, true), adde(12, 10, 3), b(4)};
    for (unsigned i = 0; i < code.size(); ++i) ram.write32(0x3000 + 4 * i, code[i]);
    std::mt19937 random(10);
    const auto value = [&] { return std::array{0u, 1u, 0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, random(), random()}[random() % 7]; };
    for (int round = 0; round < 3000; ++round) {
        Gekko cpu(ram), ref(ram);
        cpu.set_pc(0x3000);
        for (int i = 3; i < 13; ++i) cpu.set_gpr(i, value());
        cpu.set_gpr(11, round & 1 ? random() % 80 : random());
        cpu.set_xer(round & 2 ? Gekko::kXerCa : Gekko::kXerSo);
        ref.state() = cpu.state();
        for (unsigned i = 0; i < code.size(); ++i) ref.step();
        REQUIRE(jit.run(cpu, code.size()) == code.size());
        REQUIRE(cpu.state().gpr == ref.state().gpr);
        REQUIRE(cpu.xer() == ref.xer());
        REQUIRE(cpu.cr() == ref.cr());
    }
}

TEST_CASE("Gekko native links respect live destination bytes, tracing and cycle limits") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    map_link_ram(cpu);
    constexpr auto a = 0x80003000u, bpc = a + 0x1000;
    ram.write32(0x3000, addi(3, 3, 1));
    ram.write32(0x3004, b(0xFFC));
    ram.write32(0x4000, addi(4, 4, 2));
    ram.write32(0x4004, b(-0x1004));
    cpu.set_pc(a);
    while (!jit.ready(a)) {}
    while (!jit.ready(bpc)) {}
    std::uint32_t last = 0;
    REQUIRE(jit.run_chain(cpu, 17, last) == 16);
    CHECK(jit.linked_blocks() > 0);
    CHECK(jit.entries() == 8);
    CHECK(cpu.gpr(3) == 4);
    CHECK(cpu.gpr(4) == 8);
    CHECK(cpu.pc() == a);
    CHECK(last == bpc + 4);
    REQUIRE(jit.run(cpu, 16) == 2);
    CHECK(cpu.pc() == bpc);
    ram.write32(0x3000, addi(3, 3, 9));
    REQUIRE(jit.run_chain(cpu, 5, last) == 4);
    CHECK(cpu.gpr(3) == 14);
    CHECK(cpu.pc() == bpc);
    CHECK(last == a + 4);
    cpu.set_msr(Gekko::kMsrIr | Gekko::kMsrEe);
    cpu.set_external_interrupt(true);
    CHECK(jit.run_chain(cpu, 10, last) == 0);
}

TEST_CASE("Gekko hot links validate the entire target but ignore adjacent instructions") {
    if (!GekkoJit::available()) return;
    Memory ram;
    Gekko cpu(ram);
    map_link_ram(cpu);
    GekkoJit jit(ram.mem1());
    constexpr auto start = 0x80003000u, target = 0x80004000u;
    ram.write32(0x3000, li(3, 0));
    ram.write32(0x3004, b(0xFFC));
    while (!jit.ready(target)) {}
    for (const unsigned n : {2u, 7u, 8u, 9u, 16u, 17u, 31u, 64u}) {
        CAPTURE(n);
        for (unsigned i = 0; i < n - 1; ++i)
            ram.write32(0x4000 + i * 4, addi(3, 3, 1));
        ram.write32(0x4000 + (n - 1) * 4, b(4));
        cpu.set_pc(target);
        REQUIRE(jit.run(cpu, n) == n);
        const auto links = jit.linked_blocks();
        ram.write32(0x4000 + n * 4, 0xFFFFFFFF);
        std::uint32_t last = 0;
        cpu.set_pc(start);
        REQUIRE(jit.run_chain(cpu, n + 2, last) == n + 2);
        CHECK(cpu.gpr(3) == n - 1);
        CHECK(jit.linked_blocks() == links + 1);
        CHECK(last == target + (n - 1) * 4);
        // A changed word in the middle of a long block must defeat the link.
        ram.write32(0x4000 + ((n - 1) / 2) * 4, addi(3, 3, 9));
        cpu.set_pc(start);
        REQUIRE(jit.run_chain(cpu, n + 2, last) == n + 2);
        CHECK(cpu.gpr(3) == n + 7);
        CHECK(jit.linked_blocks() == links + 1);
    }
}

TEST_CASE("Gekko cache keeps LR across hot calls and commits GPRs before a guard or branch") {
    if (!GekkoJit::available()) return;
    Memory ram;
    Gekko cpu(ram);
    map_link_ram(cpu);
    GekkoJit jit(ram.mem1());
    constexpr auto start = 0x80003000u;
    ram.write32(0x3000, addi(3, 3, 7));
    ram.write32(0x3004, addi(3, 3, 8));
    ram.write32(0x3008, bl(0xF8));
    ram.write32(0x3100, mfspr(5, spr::kLr));
    ram.write32(0x3104, addi(3, 3, -1));
    ram.write32(0x3108, stw(3, 0, 4));
    ram.write32(0x310C, bclr(20, 0, false));
    while (!jit.ready(start + 0x100)) {}
    cpu.set_pc(start + 0x100);
    cpu.set_gpr(4, 0x80005000u);
    REQUIRE(jit.run(cpu, 4) == 4);
    for (bool fault : {false, true}) {
        cpu.set_pc(start);
        cpu.set_lr(0xDEAD0000u);
        cpu.set_gpr(3, 2);
        cpu.set_gpr(4, 0x80005000u + static_cast<unsigned>(fault));
        std::uint32_t last = 0;
        REQUIRE(jit.run_chain(cpu, 7, last) == (fault ? 5 : 7));
        CHECK(cpu.gpr(3) == 16);
        CHECK(cpu.gpr(5) == start + 12);
        CHECK(cpu.lr() == start + 12);
        CHECK(cpu.pc() == (fault ? start + 0x108 : start + 12));
        CHECK(last == (fault ? start + 0x104 : start + 0x10C));
    }
}

TEST_CASE("Gekko threaded dispatch returns the last successful PC when a later store guard fails") {
    if (!GekkoJit::available()) return;
    Memory ram;
    Gekko cpu(ram);
    map_link_ram(cpu);
    GekkoJit jit(ram.mem1());
    constexpr auto start = 0x80003000u;
    for (auto at : {0x3000u, 0x3100u, 0x3200u}) {
        ram.write32(at, at == 0x3200 ? stw(3, 0, 4) : addi(3, 3, 1));
        ram.write32(at + 4, b(0xFC));
        while (!jit.ready(0x80000000u + at)) {}
        cpu.set_pc(0x80000000u + at);
        cpu.set_gpr(4, 0x80005000u);
        REQUIRE(jit.run(cpu, 2) == 2);
    }
    cpu.set_gpr(3, 0);
    cpu.set_gpr(4, 0x80005001u);
    cpu.set_pc(start);
    std::uint32_t last = 0;
    REQUIRE(jit.run_chain(cpu, 20, last) == 4);
    CHECK(last == start + 0x104);
    CHECK(cpu.pc() == start + 0x200);
    CHECK(cpu.gpr(3) == 2);
    CHECK(jit.linked_blocks() == 2);
    CHECK_FALSE(jit.ready(cpu.pc()));
}

TEST_CASE("Gekko native links stop at a failing memory guard and at a polling branch") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    map_link_ram(cpu);
    constexpr auto a = 0x80003000u, poll = a + 0x20;
    ram.write32(0x3000, li(3, 7));
    ram.write32(0x3004, b(28));
    ram.write32(0x3020, lwz(0, 0, 4));
    ram.write32(0x3024, cmplwi(0, 0, 0));
    ram.write32(0x3028, bc(12, 2, -8));
    cpu.set_gpr(4, 0x80004000);
    cpu.set_pc(poll);
    REQUIRE(jit.run(cpu, 3) == 3);
    while (!jit.ready(poll)) {}
    cpu.set_pc(a);
    std::uint32_t last = 0;
    REQUIRE(jit.run_chain(cpu, 100, last) == 5);
    CHECK(last == poll + 8);
    CHECK(cpu.pc() == poll);
    CHECK(jit.linked_blocks() == 1);
    cpu.set_pc(a);
    cpu.set_gpr(4, 0xCC008000);
    REQUIRE(jit.run_chain(cpu, 100, last) == 2);
    CHECK(jit.linked_blocks() == 2);
    CHECK(last == a + 4);
    CHECK(cpu.pc() == poll);
    CHECK(cpu.state().npc == poll);
    CHECK_FALSE(jit.ready(poll));
}

TEST_CASE("a linked Gekko store can rewrite the first block before the return jump") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    map_link_ram(cpu);
    constexpr auto a = 0x80003000u, writer = a + 0x1000;
    ram.write32(0x3000, li(3, 1));
    ram.write32(0x3004, b(0xFFC));
    ram.write32(0x4000, stw(5, 0, 4));
    ram.write32(0x4004, b(-0x1004));
    cpu.set_pc(writer);
    cpu.set_gpr(4, a);
    cpu.set_gpr(5, li(3, 1));
    REQUIRE(jit.run(cpu, 2) == 2);
    while (!jit.ready(writer)) {}
    while (!jit.ready(a)) {}
    cpu.set_gpr(5, li(3, 42));
    std::uint32_t last = 0;
    // The interpreter runs the store itself.
    REQUIRE(jit.run_chain(cpu, 6, last) == 2);
    CHECK(cpu.pc() == writer);
    cpu.step();
    cpu.step();  // and the branch after it, too short a block for this JIT
    REQUIRE(jit.run_chain(cpu, 2, last) == 2);
    CHECK(cpu.gpr(3) == 42);
    CHECK(cpu.pc() == writer);
    CHECK(last == a + 4);
}

TEST_CASE("Gekko native links reject colliding targets, cold slots and changed GQR0") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    map_link_ram(cpu);
    cpu.set_msr(cpu.msr() | Gekko::kMsrFp);
    cpu.set_spr(spr::kHid2, Gekko::kHid2Lsqe);
    constexpr auto a = 0x80003000u, dest = a + 0x20;
    ram.write32(0x3000, li(3, 1));
    ram.write32(0x3004, b(28));
    ram.write32(0x3020, psq_l(1, 0, 4, 0, 0));
    ram.write32(0x3024, b(12));
    ram.write32(0x43020, li(3, 99));
    ram.write32(0x43024, b(12));
    ram.write32(0x4000, 0x40000000);
    cpu.set_gpr(4, 0x80004000);
    cpu.set_pc(dest + 0x40000);
    REQUIRE(jit.run(cpu, 2) == 2);
    while (!jit.ready(dest)) {}
    cpu.set_pc(a);
    std::uint32_t last = 0;
    REQUIRE(jit.run_chain(cpu, 4, last) == 4);
    CHECK(cpu.gpr(3) == 1);
    CHECK(cpu.ps0(1) == 2.0);
    CHECK(jit.linked_blocks() == 0);
    cpu.set_pc(a);
    cpu.set_gqr(0, 4u << 16);
    REQUIRE(jit.run_chain(cpu, 4, last) == 2);
    CHECK(cpu.pc() == dest);
    CHECK(last == a + 4);
    cpu.set_pc(a);
    cpu.set_gqr(0, 0);
    REQUIRE(jit.run_chain(cpu, 4, last) == 2);
    CHECK(jit.linked_blocks() == 0);
}

TEST_CASE("Gekko JIT alternating memory and paired blocks preserve results at an event boundary") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    cpu.set_pc(0x3000);
    cpu.set_msr(Gekko::kMsrFp | Gekko::kMsrDr);
    cpu.set_spr(spr::kDbat0u, 0x800001FFu);
    cpu.set_spr(spr::kDbat0l, 2);
    cpu.set_gpr(4, 0x80004000);
    cpu.set_ps(1, 1.0, 2.0);
    ram.write32(0x3000, ps_add(2, 2, 1));
    ram.write32(0x3004, stfs(2, 0, 4));
    ram.write32(0x3008, b(8)); // Force a block boundary independently of store policy.
    ram.write32(0x3010, addi(5, 5, 1));
    ram.write32(0x3014, b(-20));
    while (!jit.ready(0x3000)) {}
    while (!jit.ready(0x3010)) {}
    std::uint32_t last = 0;
    REQUIRE(jit.run_chain(cpu, 29, last) == 28);
    CHECK(cpu.pc() == 0x3010);
    CHECK(last == 0x3008);
    CHECK(cpu.gpr(5) == 5);
    CHECK(cpu.ps1(2) == 12.0);
    CHECK(ram.read32(0x4000) == 0x40C00000);
}

TEST_CASE("Gekko JIT handles paired cancellation, overflow, denormals and aliased destinations") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    const std::array code{ps_add(1, 1, 2), ps_sub(2, 2, 1), ps_muls0(3, 2, 3),
                          ps_muls1(4, 1, 2), ps_mul(5, 3, 4), fsub(6, 1, 2),
                          fadds(7, 3, 4), fmul(8, 2, 1), b(8)};
    std::uint32_t at = 0x3000;
    for (auto word : code) {
        ram.write32(at, word);
        at += 4;
    }
    for (std::uint32_t mode : {0u, Gekko::kFpscrNi, Gekko::kFpscrVe, 3u}) {
        for (double value : {0.0, -0.0, 0x1p-145, 0x1p-126, 0x1p127, 0x1p-1024, 3.125, -0.125,
                             std::bit_cast<double>(0x7FF0000000000000ull)}) {
            Gekko cpu(ram), ref(ram);
            cpu.set_pc(0x3000);
            cpu.set_fpscr(mode);
            cpu.set_msr(Gekko::kMsrFp);
            cpu.set_ps(1, value, value);
            cpu.set_ps(2, -value, value);
            cpu.set_ps(3, 0.3, -17.0);
            ref.state() = cpu.state();
            for (std::size_t i = 0; i < code.size(); ++i) ref.step();
            REQUIRE(jit.run(cpu, 16) == code.size());
            CHECK(cpu.fpscr() == ref.fpscr());
            for (int i = 1; i <= 8; ++i) {
                CHECK(std::bit_cast<std::uint64_t>(cpu.ps0(i)) == std::bit_cast<std::uint64_t>(ref.ps0(i)));
                CHECK(std::bit_cast<std::uint64_t>(cpu.ps1(i)) == std::bit_cast<std::uint64_t>(ref.ps1(i)));
            }
        }
    }
}

TEST_CASE("Gekko chains through a single branch, including the last cycle before an event") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1(), 1);
    Gekko cpu(ram);
    cpu.set_pc(0x3000);
    ram.write32(0x3000, addi(3, 3, 1));
    ram.write32(0x3004, b(12));
    ram.write32(0x3010, b(-16));
    while (!jit.ready(0x3000)) {}
    while (!jit.ready(0x3010)) {}
    std::uint32_t last = 0;
    REQUIRE(jit.run_chain(cpu, 9, last) == 9);
    CHECK(last == 0x3010);
    CHECK(cpu.pc() == 0x3000);
    CHECK(cpu.gpr(3) == 3);
    ram.write32(0x3010, b(8));
    REQUIRE(jit.run_chain(cpu, 3, last) == 3);
    CHECK(cpu.pc() == 0x3018);
    CHECK(cpu.state().npc == 0x3018);
}

TEST_CASE("Gekko chains variable rotates, carry subtraction, leading zeros and negation") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    const std::array code{rlwnm(4, 3, 4, 29, 5, true), subfc(6, 5, 4, false, true),
                          cntlzw(7, 6), neg(8, 6, false, true)};
    std::uint32_t at = 0x3000;
    for (auto word : code) {
        ram.write32(at, word);
        at += 4;
    }
    for (auto shift : {0u, 1u, 31u, 33u, 0xFFFFFFFFu}) {
        for (auto rhs : {0u, 0x80000000u, 0xFFFFFFFFu}) {
            Gekko cpu(ram), ref(ram);
            cpu.set_pc(0x3000);
            cpu.set_gpr(3, 0x80000000u);
            cpu.set_gpr(4, shift);
            cpu.set_gpr(5, rhs);
            cpu.state().xer = 0xA0000000u;
            ref.state() = cpu.state();
            for (std::size_t i = 0; i < code.size(); ++i) ref.step();
            REQUIRE(jit.run(cpu, 4) == 4);
            CHECK(cpu.state().gpr == ref.state().gpr);
            CHECK(cpu.state().xer == ref.state().xer);
            CHECK(cpu.state().cr == ref.state().cr);
        }
    }
}

TEST_CASE("Gekko JIT reads MSR only in supervisor mode") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    ram.write32(0x3000, mfmsr(3));
    ram.write32(0x3004, b(-4));
    cpu.set_pc(0x3000);
    cpu.set_msr(Gekko::kMsrEe);
    REQUIRE(jit.run(cpu, 2) == 2);
    CHECK(cpu.gpr(3) == Gekko::kMsrEe);
    cpu.set_msr(Gekko::kMsrPr);
    CHECK(jit.run(cpu, 2) == 0);
    CHECK(cpu.gpr(3) == Gekko::kMsrEe);
}

TEST_CASE("Gekko JIT leaves short blocks to the interpreter when requested") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1(), 3);
    Gekko cpu(ram);
    cpu.set_pc(0x3000);
    ram.write32(0x3000, li(3, 42));
    ram.write32(0x3004, b(8));
    CHECK(jit.run(cpu, 16) == 0);
    CHECK(cpu.pc() == 0x3000);
    CHECK(cpu.gpr(3) == 0);
    CHECK(jit.code_bytes() == 0);
    cpu.set_pc(0x3010);
    ram.write32(0x3010, li(3, 42));
    ram.write32(0x3014, addi(3, 3, 1));
    ram.write32(0x3018, b(8));
    REQUIRE(jit.run(cpu, 16) == 3);
    CHECK(cpu.gpr(3) == 43);
    CHECK(jit.entries() == 1);
}

TEST_CASE("Gekko JIT supports indexed and update forms with signed halfwords and aliasing") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    cpu.set_msr(Gekko::kMsrFp | Gekko::kMsrDr);
    cpu.set_spr(spr::kDbat0u, 0x800001FFu);
    cpu.set_spr(spr::kDbat0l, 2);
    cpu.set_pc(0x3000);
    cpu.set_gpr(4, 0x80004000u);
    cpu.set_gpr(5, 4);
    ram.write32(0x4004, 0xBEEF0011);
    const std::array code{lwzux(6, 4, 5), lhax(7, 0, 4), stwu(4, 4, 4), lwzu(8, -4, 4),
                          lha(9, 0, 4), lfsx(1, 4, 5), stfsx(1, 4, 5), stwux(6, 4, 5), b(4)};
    std::uint32_t at = 0x3000;
    for (auto w : code) {
        ram.write32(at, w);
        at += 4;
    }
    REQUIRE(jit.run(cpu, code.size()) == code.size());
    CHECK(cpu.gpr(4) == 0x80004008);
    CHECK(cpu.gpr(6) == 0xBEEF0011);
    CHECK(cpu.gpr(7) == 0xFFFFBEEF);
    CHECK(cpu.gpr(8) == 0xBEEF0011);
    CHECK(cpu.gpr(9) == 0xFFFFBEEF);
    CHECK(ram.read32(0x4008) == 0xBEEF0011);
    CHECK(cpu.ps0(1) == static_cast<double>(std::bit_cast<float>(0x80004004u)));
    cpu.set_pc(0x3000);
    cpu.set_gpr(4, 0x80FFFFFCu);
    CHECK(jit.run(cpu, code.size()) == 0);
    CHECK(cpu.gpr(4) == 0x80FFFFFCu);
    cpu.set_gpr(4, 0x80004001u);
    CHECK(jit.run(cpu, code.size()) == 0);
    CHECK(cpu.gpr(4) == 0x80004001u);
}

TEST_CASE("Gekko JIT groups floating stores but never runs overwritten code") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    cpu.set_msr(Gekko::kMsrFp | Gekko::kMsrDr);
    cpu.set_spr(spr::kDbat0u, 0x800001FFu);
    cpu.set_spr(spr::kDbat0l, 2);
    cpu.set_ps(1, 2.5, 0.0);
    cpu.set_gpr(4, 0x80004000);
    cpu.set_pc(0x3000);
    ram.write32(0x3000, stfs(1, 0, 4));
    ram.write32(0x3004, stfs(1, 4, 4));
    ram.write32(0x3008, lfs(2, 4, 4));
    ram.write32(0x300C, b(4));
    REQUIRE(jit.run(cpu, 4) == 4);
    CHECK(cpu.ps0(2) == 2.5);
    CHECK(ram.read32(0x4000) == 0x40200000);
    cpu.set_pc(0x3000);
    cpu.set_gpr(4, 0x80003004);
    CHECK(jit.run(cpu, 4) == 0);
    CHECK(cpu.pc() == 0x3000);
    cpu.step();
    CHECK(ram.read32(0x3004) == 0x40200000);
}

// What a restarted game's apploader ends with (0x81300580 on): it clears the memory it is in and
// jumps to the game. The hardware goes on from the instruction cache.
TEST_CASE("a loop that clears its own code goes on from the instruction cache") {
    for (const bool native : {false, true}) {
        if (native && !GekkoJit::available()) continue;
        for (const bool cached : {true, false}) {
            CAPTURE(native);
            CAPTURE(cached);
            const auto disc = polling_disc("gekko_clears_itself");
            const auto gc = GameCube::create(disc);
            REQUIRE(gc);
            REQUIRE(gc->set_cpu_jit(native));
            auto& ram = gc->memory();
            constexpr std::uint32_t start = 0x01300580, game = 0x00500000;
            constexpr std::array<std::uint32_t, 13> code{
                0x7C0004AC, 0x4C00012C, 0x7FA903A6, 0x38000000, 0x48000020,  // sync; isync; mtctr r29; li r0,0; b
                0x7C1E07EC, 0x7C1E00AC, 0x3BDE0020, 0x4200FFF4,              // dcbz 0,r30; dcbf; addi; bdnz
                0x48000004, 0x7FE803A6, 0x4E800020, 0x4BFFFFE4};             // b; mtlr r31; blr; b (to the loop)
            for (std::uint32_t i = 0; i < code.size(); ++i) ram.write32(start + i * 4, code[i]);
            ram.write32(game, li(3, 42));
            ram.write32(game + 4, b(0));
            ram.write32(0x01380000 - 4, 0x12345678);
            auto& cpu = gc->cpu();
            cpu.set_pc(0x80000000 | start);
            cpu.set_gpr(3, 0);
            cpu.set_gpr(29, 0x80000 / 32);
            cpu.set_gpr(30, 0x81300000);
            cpu.set_gpr(31, 0x80000000 | game);
            if (!cached) cpu.set_spr(spr::kHid0, cpu.spr(spr::kHid0) & ~Gekko::kHid0Ice);
            if (!cached) {
                CHECK_THROWS_AS(gc->run_field(), GekkoError);
                CHECK(cpu.pc() == 0x81300598);
                continue;
            }
            gc->run_field();
            CHECK(cpu.gpr(3) == 42);
            bool clear = true;
            for (std::uint32_t at = 0x01300000; at < 0x01380000; at += 4) clear = clear && ram.read32(at) == 0;
            CHECK(clear);
            // New code there runs at once.
            ram.write32(start, li(3, 7));
            cpu.set_pc(0x80000000 | start);
            gc->step();
            CHECK(cpu.gpr(3) == 7);
        }
    }
}

TEST_CASE("Gekko JIT validates both BATs, word-aligned pairs and code page crossings") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    cpu.set_msr(Gekko::kMsrDr | Gekko::kMsrFp);
    cpu.set_spr(spr::kHid2, Gekko::kHid2Lsqe);
    cpu.state().dbat = {0x800001FF, 2, 0xC0001FFF, 42, 0x810000FF, 0x01000002};
    cpu.set_ps(1, 1, 2);
    ram.write32(0x3000, psq_st(1, 0, 4, 0, 0));
    ram.write32(0x3004, psq_l(2, 0, 4, 0, 0));
    cpu.set_pc(0x3000);
    cpu.set_gpr(4, 0x81000004);
    REQUIRE(jit.run(cpu, 2) == 2);
    CHECK(cpu.ps1(2) == 2);
    CHECK(ram.read32(0x1000004) == 0x3F800000);
    cpu.set_pc(0x3000);
    cpu.state().dbat[5] = 0x01000001;
    CHECK(jit.run(cpu, 2) == 0);
    cpu.state().dbat[5] = 0x01000002;
    // DBAT1 comes first and maps the same address to 0.
    cpu.state().dbat[2] = 0x810000FF;
    ram.write32(0x1000004, 0);
    REQUIRE(jit.run(cpu, 2) == 2);
    CHECK(ram.read32(4) == 0x3F800000);
    CHECK(ram.read32(0x1000004) == 0);
    cpu.set_pc(0x3000);
    cpu.state().dbat[2] = 0xC0001FFF;
    cpu.set_gpr(4, 0x817FFFFC);
    CHECK(jit.run(cpu, 2) == 0);
    cpu.set_gpr(4, 0x80002FFC);
    CHECK(jit.run(cpu, 2) == 0);
    CHECK(ram.read32(0x3000) == psq_st(1, 0, 4, 0, 0));
}

TEST_CASE("Gekko JIT shifts, sign extension, multiply and privileged cache hints match the interpreter") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    const std::array code{srawi(4, 3, 7, true), extsh(5, 4), extsb(6, 3), x_form(31, 7, 5, 6, 235),
                          nor(8, 6, 7), x_form(31, 0, 0, 3, 470), b(4)};
    for (unsigned i = 0; i < code.size(); ++i) ram.write32(0x3000 + 4 * i, code[i]);
    for (auto value : {0u, 0x80000000u, 0x80000001u, 0xFFFF8081u, 0x0001FF07u}) {
        Gekko cpu(ram), ref(ram);
        cpu.set_pc(0x3000);
        cpu.set_gpr(3, value);
        cpu.set_xer(Gekko::kXerSo | Gekko::kXerCa);
        ref.state() = cpu.state();
        for (unsigned i = 0; i < code.size(); ++i) ref.step();
        // Whole the first time, in two pieces after the part below.
        auto ran = jit.run(cpu, 16);
        if (ran != code.size()) ran += jit.run(cpu, 16);
        REQUIRE(ran == code.size());
        CHECK(cpu.state().gpr == ref.state().gpr);
        CHECK(cpu.xer() == ref.xer());
        CHECK(cpu.cr() == ref.cr());
        cpu.set_pc(0x3000);
        // In user mode only what comes before the privileged instruction runs.
        cpu.set_msr(Gekko::kMsrPr);
        CHECK(jit.run(cpu, 16) == 5);
        CHECK(cpu.pc() == 0x3014);
        CHECK(jit.run(cpu, 16) == 0);
        cpu.set_msr(0);
        CHECK(jit.run(cpu, 16) == 2);
    }
}

TEST_CASE("Gekko JIT guards all words in a register transfer and reloads overwritten registers") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    cpu.set_msr(Gekko::kMsrDr);
    cpu.state().dbat = {0x800001FF, 2};
    cpu.set_gpr(4, 0x80004000);
    cpu.set_gpr(30, 0xABCDEF12);
    cpu.set_gpr(31, 0x98765432);
    cpu.set_pc(0x3000);
    const std::array code{stmw(30, 0, 4), li(31, 2), lmw(30, 0, 4), rlwimi(30, 31, 0, 0, 15, true),
                          mfcr(7), b(4)};
    for (unsigned i = 0; i < code.size(); ++i) ram.write32(0x3000 + 4 * i, code[i]);
    REQUIRE(jit.run(cpu, 10) == code.size());
    CHECK(cpu.gpr(30) == 0x9876EF12);
    CHECK(cpu.gpr(31) == 0x98765432);
    CHECK(cpu.gpr(7) == 0x80000000);
    cpu.set_pc(0x3000);
    cpu.set_gpr(4, 0x80002FFC);
    CHECK(jit.run(cpu, 10) == 0);
    cpu.set_gpr(4, 0x80FFFFFC);
    CHECK(jit.run(cpu, 10) == 0);
}

TEST_CASE("Gekko paired arithmetic matches both lanes and flags at the single normal boundary") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    for (auto word : {ps_add(1, 1, 3), ps_mul(2, 1, 2), ps_madds0(2, 1, 2, 3),
                      ps_msub(3, 1, 2, 3), ps_nmadd(1, 1, 2, 3), ps_nmsub(2, 1, 2, 3)}) {
        ram.write32(0x3000, word | 1u); // Rc also copies exception summaries to CR1.
        ram.write32(0x3004, b(4));
        for (auto mode : {0u, Gekko::kFpscrNi}) {
            for (double x : {0.0, -0.0, 0x1p-149, 0x1.ffffffp-127, -0x1p-126, 0x1p-1024,
                             0x1.0000008p0, 0x1p128, std::bit_cast<double>(0x7FF0000000000099ull)}) {
                Gekko cpu(ram), ref(ram);
                cpu.set_pc(0x3000);
                cpu.set_msr(Gekko::kMsrFp);
                cpu.set_fpscr(mode);
                cpu.set_cr(0xABCDEFFF);
                cpu.set_ps(1, x, 1.0);
                cpu.set_ps(2, 1.0, -x);
                cpu.set_ps(3, -0.0, 0.0);
                ref.state() = cpu.state();
                ref.step();
                ref.step();
                REQUIRE(jit.run(cpu, 2) == 2);
                const int d = (word >> 21) & 31;
                CHECK(std::bit_cast<std::uint64_t>(cpu.ps0(d)) == std::bit_cast<std::uint64_t>(ref.ps0(d)));
                CHECK(std::bit_cast<std::uint64_t>(cpu.ps1(d)) == std::bit_cast<std::uint64_t>(ref.ps1(d)));
                CHECK(cpu.fpscr() == ref.fpscr());
                CHECK(cpu.cr() == ref.cr());
            }
        }
    }
}

TEST_CASE("Gekko JIT fused operations preserve rounding, aliased sources and exception flags") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    const std::array code{ps_madds0(4, 1, 2, 3), ps_madds1(5, 1, 2, 3), ps_nmadd(6, 1, 2, 3),
                          fmadd(7, 1, 2, 3), fmadds(1, 1, 2, 3), b(4)};
    for (unsigned i = 0; i < code.size(); ++i) ram.write32(0x3000 + 4 * i, code[i]);
    for (unsigned rn = 0; rn < 4; ++rn) {
        for (double c : {1.0, -0.125, 1.0e80, std::bit_cast<double>(0x7FF0000000000042ull)}) {
            Gekko cpu(ram), ref(ram);
            cpu.set_pc(0x3000);
            cpu.set_msr(Gekko::kMsrFp);
            cpu.state().fpscr = rn;
            cpu.set_ps(1, 1.0, -2.0);
            cpu.set_ps(2, c, 1.5);
            cpu.set_ps(3, 0x1p-24, -0.5);
            ref.state() = cpu.state();
            for (unsigned i = 0; i < code.size(); ++i) ref.step();
            REQUIRE(jit.run(cpu, 16) == code.size());
            for (int i = 1; i <= 7; ++i) {
                CHECK(std::bit_cast<std::uint64_t>(cpu.ps0(i)) == std::bit_cast<std::uint64_t>(ref.ps0(i)));
                CHECK(std::bit_cast<std::uint64_t>(cpu.ps1(i)) == std::bit_cast<std::uint64_t>(ref.ps1(i)));
            }
            CHECK(cpu.state().fpscr == ref.state().fpscr);
        }
    }
}

TEST_CASE("a native branch observes a new CR field after a floating compare") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    cpu.set_msr(Gekko::kMsrFp);
    cpu.set_gpr(3, 0);
    ram.write32(0x3000, cmpwi(0, 3, 0));
    ram.write32(0x3004, fcmpu(0, 1, 2));
    ram.write32(0x3008, bc(12, 2, -8));
    for (double input : {1.0, 2.0}) {
        cpu.set_pc(0x3000);
        cpu.set_ps(1, input, 0);
        cpu.set_ps(2, 2.0, 0);
        REQUIRE(jit.run(cpu, 3) == 3);
        CHECK(cpu.pc() == (input == 2.0 ? 0x3000u : 0x300Cu));
        CHECK(cpu.state().npc == cpu.pc());
    }
}

TEST_CASE("Gekko JIT forward exits retire only executed instructions and preserve LR") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    const std::array code{d_form(11, 0, 3, 0), bc(12, 2, 12, true), li(4, 42), b(4)};
    for (unsigned i = 0; i < code.size(); ++i) ram.write32(0x3000 + 4 * i, code[i]);
    for (unsigned input : {0u, 1u}) {
        Gekko cpu(ram);
        cpu.set_pc(0x3000);
        cpu.set_gpr(3, input);
        REQUIRE(jit.run(cpu, 4) == (input ? 4 : 2));
        CHECK(cpu.pc() == 0x3010);
        CHECK(cpu.state().npc == cpu.pc());
        CHECK(cpu.lr() == 0x3008);
        CHECK(cpu.gpr(4) == (input ? 42 : 0));
    }
}

TEST_CASE("Gekko JIT single helpers preserve exceptional bits and fill the correct second lane") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram), ref(ram);
    for (auto* c : {&cpu, &ref}) {
        c->set_msr(Gekko::kMsrFp | Gekko::kMsrDr);
        c->set_spr(spr::kDbat0u, 0x800001FFu);
        c->set_spr(spr::kDbat0l, 2);
        c->set_spr(spr::kHid2, Gekko::kHid2Lsqe);
    }
    ram.write32(0x3000, psq_l(1, 0, 4, 1, 0));
    ram.write32(0x3004, lfs(2, 0, 4));
    ram.write32(0x3008, psq_l(3, 0, 4, 0, 0));
    ram.write32(0x300C, psq_st(1, 8, 4, 1, 0));
    ram.write32(0x3010, stfs(2, 16, 4));
    ram.write32(0x3014, psq_st(3, 20, 4, 0, 0));
    for (auto bits : {0x80000000u, 0x7F800001u, 1u, 0x7F7FFFFFu, 0xFF800000u, 0x00800000u,
                      0x007FFFFFu, 0xFFA12345u, 0x3F800000u}) {
        for (auto base : {0x4000u, 0x5000u}) {
            ram.write32(base, bits);
            ram.write32(base + 4, bits == 0x3F800000u ? 0xFF800001u : 0xC0000000u);
            ram.write32(base + 12, 0xDEADBEEFu);
        }
        cpu.set_pc(0x3000);
        ref.set_pc(0x3000);
        cpu.set_gpr(4, 0x80004000);
        ref.set_gpr(4, 0x80005000);
        REQUIRE(jit.run(cpu, 6) == 6);
        for (int i = 0; i < 6; ++i) ref.step();
        for (int i = 1; i <= 3; ++i) {
            CHECK(std::bit_cast<std::uint64_t>(cpu.ps0(i)) == std::bit_cast<std::uint64_t>(ref.ps0(i)));
            CHECK(std::bit_cast<std::uint64_t>(cpu.ps1(i)) == std::bit_cast<std::uint64_t>(ref.ps1(i)));
        }
        for (unsigned off = 8; off < 28; off += 4) CHECK(ram.read32(0x4000 + off) == ram.read32(0x5000 + off));
    }
}

TEST_CASE("Gekko JIT scalar and PSQ stores match the interpreter across all double exponents") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram), ref(ram);
    map_link_ram(cpu);
    cpu.set_msr(cpu.msr() | Gekko::kMsrFp);
    cpu.set_spr(spr::kHid2, Gekko::kHid2Lsqe);
    ram.write32(0x3000, stfs(1, 0, 4));
    ram.write32(0x3004, psq_st(1, 4, 4, 1, 0));
    ram.write32(0x3008, psq_st(1, 8, 4, 0, 0));
    ram.write32(0x300C, b(4));
    for (std::uint64_t exp = 0; exp < 2048; ++exp) {
        for (auto sign : {0ULL, 1ULL << 63}) {
            const auto a = sign | (exp << 52) | 0x0007654321ABCDEFULL;
            const auto b_bits = ~a;
            cpu.set_pc(0x80003000);
            cpu.set_ps(1, std::bit_cast<double>(a), std::bit_cast<double>(b_bits));
            cpu.set_gpr(4, 0x80004FF4);  // Pair crosses a page boundary.
            ref.state() = cpu.state();
            ref.set_gpr(4, 0x80006FF4);
            for (int i = 0; i < 3; ++i) ref.step();
            REQUIRE(jit.run(cpu, 4) == 4);
            for (unsigned i = 0; i < 16; i += 4)
                CHECK(ram.read32(0x4FF4 + i) == ram.read32(0x6FF4 + i));
        }
    }
}

TEST_CASE("Gekko paired stores preserve signs, flush tiny values and truncate arbitrary doubles") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram), ref(ram);
    map_link_ram(cpu);
    cpu.set_msr(cpu.msr() | Gekko::kMsrFp);
    cpu.set_spr(spr::kHid2, Gekko::kHid2Lsqe);
    ram.write32(0x3000, psq_st(1, 0, 4, 0, 0));
    ram.write32(0x3004, b(4));
    constexpr std::uint64_t bits[]{0, 0x8000000000000000ULL, 1, 0xB80FFFFFFFFFFFFFULL,
        0x3810000000000000ULL, 0x3FF000001FFFFFFFULL, 0x400123456789ABCDULL,
        0x7FEFFFFFFFFFFFFFULL, 0xFFF0000000000000ULL, 0x7FF123456789FFFFULL};
    for (auto a : bits) {
        for (auto b : bits) {
            cpu.set_pc(0x80003000);
            cpu.set_ps(1, std::bit_cast<double>(a), std::bit_cast<double>(b));
            cpu.set_gpr(4, 0x80004004);
            ref.state() = cpu.state();
            ref.set_gpr(4, 0x80005004);
            ref.step();
            REQUIRE(jit.run(cpu, 2) == 2);
            CHECK(ram.read32(0x4004) == ram.read32(0x5004));
            CHECK(ram.read32(0x4008) == ram.read32(0x5008));
        }
    }
}

TEST_CASE("Gekko chains quantized transfers with live formats and guards the executing page") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    cpu.set_fastmem(ram.mem1());
    cpu.set_msr(Gekko::kMsrFp | Gekko::kMsrDr);
    cpu.set_spr(spr::kDbat0u, 0x800001FFu);
    cpu.set_spr(spr::kDbat0l, 2);
    cpu.set_spr(spr::kHid2, Gekko::kHid2Lsqe);
    ram.write32(0x3000, psq_lu(1, 2, 4, 0, 5));
    ram.write32(0x3004, psq_stu(1, 8, 4, 0, 6));
    ram.write32(0x3008, addi(5, 4, 1));
    cpu.set_pc(0x3000);
    cpu.set_gpr(4, 0x80004000);
    ram.write32(0x4002, 0xFFFC0300);
    cpu.set_gqr(5, 0x01070000); // signed halfwords divided by two
    cpu.set_gqr(6, 6); // signed bytes, saturated
    REQUIRE(jit.run(cpu, 3) == 3);
    CHECK(cpu.ps0(1) == -2.0);
    CHECK(cpu.ps1(1) == 384.0);
    CHECK(ram.read16(0x400A) == 0xFE7F);
    CHECK(cpu.gpr(5) == 0x8000400B);
    cpu.set_pc(0x3000);
    cpu.set_gpr(4, 0x80004000);
    cpu.set_gqr(5, 4u << 16);
    cpu.set_gqr(6, 5);
    REQUIRE(jit.run(cpu, 3) == 3);
    CHECK(ram.read32(0x400A) == 0x00FF00FC);
    cpu.set_pc(0x3000);
    cpu.set_gpr(4, 0x80002FF4);
    CHECK(jit.run(cpu, 3) == 1);
    CHECK(cpu.pc() == 0x3004);
    CHECK(cpu.gpr(4) == 0x80002FF6);
    CHECK(ram.read32(0x3000) == psq_lu(1, 2, 4, 0, 5));
    cpu.set_pc(0x3000);
    cpu.set_gqr(5, 2u << 16); // reserved type must fault in the interpreter
    CHECK(jit.run(cpu, 3) == 0);
    CHECK(cpu.gpr(4) == 0x80002FF6);
}

TEST_CASE("quantized transfers match the interpreter in every format, scale and rounding mode") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram), ref(ram);
    cpu.set_fastmem(ram.mem1());
    map_link_ram(cpu);
    cpu.set_msr(cpu.msr() | Gekko::kMsrFp);
    cpu.set_spr(spr::kHid2, Gekko::kHid2Lsqe);
    constexpr std::uint64_t special[]{0, 0x8000000000000000ULL, 1, 0xB80FFFFFFFFFFFFFULL, 0x3810000000000000ULL,
        0x3FF000001FFFFFFFULL, 0x40DFFFFFFFFFFFFFULL, 0xC0E0000020000001ULL, 0x7FEFFFFFFFFFFFFFULL, 0x7FF0000000000000ULL,
        0xFFF0000000000000ULL, 0x7FF123456789FFFFULL, 0x7FF8000000000000ULL};
    std::mt19937_64 rng(11);
    const auto lane = [&] {
        if (rng() % 4 == 0) return std::bit_cast<double>(special[rng() % std::size(special)]);
        return std::ldexp(static_cast<double>(static_cast<std::int64_t>(rng())), static_cast<int>(rng() % 40) - 75);
    };
    int native = 0;
    for (int one = 0; one < 2; ++one) {
        // A load through GQR5 and a store through GQR6, each at any byte.
        const auto at = static_cast<std::uint32_t>(0x3000 + 0x40 * one);
        ram.write32(at, psq_l(1, 0, 4, one, 5));
        ram.write32(at + 4, psq_st(2, 0, 5, one, 6));
        ram.write32(at + 8, b(4));
        for (int i = 0; i < 6000; ++i) {
            constexpr std::uint32_t types[]{0, 4, 5, 6, 7};
            const auto format = [&] { return types[rng() % 5] | static_cast<std::uint32_t>(rng() % 64) << 8; };
            cpu.set_gqr(5, format() << 16);
            cpu.set_gqr(6, format());
            cpu.state().fpscr = static_cast<std::uint32_t>(rng() % 4) | (rng() % 2 ? Gekko::kFpscrNi : 0);
            const auto offset = static_cast<std::uint32_t>(rng() % 8);
            ram.write64(0x4000, rng()), ram.write64(0x4008, rng());
            for (std::uint32_t k = 0; k < 16; k += 8) ram.write64(0x5000 + k, ~0ull), ram.write64(0x6000 + k, ~0ull);
            cpu.set_pc(0x80000000u + at);
            cpu.set_ps(2, lane(), lane());
            cpu.set_gpr(4, 0x80004000u + offset);
            cpu.set_gpr(5, 0x80005000u + offset);
            ref.state() = cpu.state();
            ref.set_gpr(5, 0x80006000u + offset);
            ref.step(), ref.step();
            CAPTURE(cpu.state().fpscr);
            CAPTURE(cpu.state().gqr[5]);
            CAPTURE(cpu.state().gqr[6]);
            // An unaligned one can be the interpreter's.
            const auto done = jit.run(cpu, 3);
            native += done == 3;
            for (auto n = done; n < 2; ++n) cpu.step();
            REQUIRE(std::bit_cast<std::uint64_t>(cpu.ps0(1)) == std::bit_cast<std::uint64_t>(ref.ps0(1)));
            REQUIRE(std::bit_cast<std::uint64_t>(cpu.ps1(1)) == std::bit_cast<std::uint64_t>(ref.ps1(1)));
            REQUIRE(ram.read64(0x5000) == ram.read64(0x6000));
            REQUIRE(ram.read64(0x5008) == ram.read64(0x6008));
        }
    }
    CHECK(native > 2000);
}

// The time base in the middle of a chain is what the interpreter reads there, and what goes with
// it in Spider-Man 2's most used code: indexed paired transfers, addme and all the CR operations.
TEST_CASE("native chains read the exact time base and run indexed paired transfers") {
    if (!GekkoJit::available()) return;
    std::mt19937 rng(3);
    const auto pick = [&](std::uint32_t n) { return static_cast<int>(rng() % n); };
    std::uint64_t native = 0, all = 0;
    for (int round = 0; round < 40; ++round) {
        CAPTURE(round);
        Memory ram, ref_ram;
        GekkoJit jit(ram.mem1());
        Gekko cpu(ram), ref(ref_ram);
        cpu.set_fastmem(ram.mem1());
        map_link_ram(cpu);
        cpu.set_msr(cpu.msr() | Gekko::kMsrFp);
        cpu.set_spr(spr::kHid2, Gekko::kHid2Lsqe);
        std::uint32_t to = 0x3000;
        const auto put = [&](std::uint32_t word) {
            ram.write32(to, word);
            ref_ram.write32(to, word);
            to += 4;
        };
        constexpr int tbl = 268, tbu = 269;
        const auto mftb = [](int d, int number) { return x_form(31, d, number & 31, number >> 5, 371); };
        for (int n = 40; n > 0; --n) {
            const int d = 5 + pick(6);
            switch (pick(8)) {
            case 0: case 1: put(mftb(d, tbl)); break;
            case 2: put(mftb(d, tbu)); break;
            case 3: put(addme(d, 5 + pick(6), false, pick(2) != 0)); break;
            case 4: {
                constexpr int xos[]{33, 129, 193, 225, 257, 289, 417, 449};
                put(x_form(19, pick(32), pick(32), pick(32), xos[pick(8)]));
                break;
            }
            // psq_lx, psq_stx and their updates: frS, rA, rB, W, the GQR.
            case 5: put(x_form(4, pick(4), 16, 17, pick(2) << 5 | 6) | static_cast<std::uint32_t>(pick(2) << 10 | pick(8) << 7)); break;
            case 6: put(x_form(4, pick(4), 16, 17, pick(2) << 5 | 7) | static_cast<std::uint32_t>(pick(2) << 10 | pick(8) << 7)); break;
            default: put(add(d, 5 + pick(6), 5 + pick(6))); break;
            }
        }
        put(rlwinm(16, 16, 0, 20, 31));  // the address back into its page
        put(addis(16, 16, static_cast<int>(0xFFFF8000)));
        put(addi(16, 16, 0x4000));
        put(b(0x3000 - static_cast<int>(to)));
        for (std::uint32_t i = 0; i < 0x2100; i += 4) {
            const auto word = static_cast<std::uint32_t>(rng());
            ram.write32(0x4000 + i, word), ref_ram.write32(0x4000 + i, word);
        }
        constexpr std::uint32_t types[]{0, 4, 5, 6, 7};
        for (int i = 0; i < 8; ++i)
            cpu.set_gqr(i, types[pick(5)] | static_cast<std::uint32_t>(pick(64)) << 8 | types[pick(5)] << 16 | static_cast<std::uint32_t>(pick(64)) << 24);
        for (int i = 5; i < 11; ++i) cpu.set_gpr(i, static_cast<std::uint32_t>(rng()));
        cpu.set_gpr(16, 0x80004000), cpu.set_gpr(17, 8);
        cpu.set_pc(0x80003000);
        cpu.state().tb = 0x1FFFFFE00ull + rng() % 64;
        ref.state() = cpu.state();
        std::uint32_t remainder = static_cast<std::uint32_t>(pick(12)), ref_remainder = remainder;
        const auto retire = [](Gekko& on, std::uint32_t& rest, std::uint32_t count) {
            rest += count;
            on.advance_timebase(rest / 12);
            rest %= 12;
        };
        for (int run = 0; run < 400; ++run) {
            std::uint32_t last = 0;
            auto count = jit.run_chain(cpu, 1 + rng() % 300, last, remainder);
            native += count;
            if (!count) cpu.step(), count = 1;
            retire(cpu, remainder, count);
            all += count;
            for (std::uint32_t i = 0; i < count; ++i) ref.step(), retire(ref, ref_remainder, 1);
            REQUIRE(cpu.pc() == ref.pc());
            REQUIRE(cpu.state().tb == ref.state().tb);
            REQUIRE(cpu.state().gpr == ref.state().gpr);
            REQUIRE(cpu.state().cr == ref.state().cr);
            REQUIRE(cpu.state().xer == ref.state().xer);
            for (int f = 0; f < 4; ++f) {
                REQUIRE(std::bit_cast<std::uint64_t>(cpu.ps0(f)) == std::bit_cast<std::uint64_t>(ref.ps0(f)));
                REQUIRE(std::bit_cast<std::uint64_t>(cpu.ps1(f)) == std::bit_cast<std::uint64_t>(ref.ps1(f)));
            }
        }
        for (std::uint32_t i = 0; i < 0x2100; i += 4) REQUIRE(ram.read32(0x4000 + i) == ref_ram.read32(0x4000 + i));
    }
    CHECK(native * 10 > all * 9);
}

TEST_CASE("Gekko JIT guards floating memory operations and paired quantization") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    cpu.set_pc(0x3000);
    cpu.set_msr(Gekko::kMsrFp | Gekko::kMsrDr);
    cpu.set_spr(spr::kDbat0u, 0x800001FFu);
    cpu.set_spr(spr::kDbat0l, 2);
    cpu.set_gpr(4, 0x80004008);
    ram.write32(0x4000, 0x3F800000);
    ram.write32(0x4004, 0xC0000000);
    ram.write32(0x3000, psq_l(1, -8, 4, 0, 0));
    ram.write32(0x3004, lfs(2, -4, 4));
    ram.write32(0x3008, ps_add(3, 1, 2));
    ram.write32(0x300C, psq_st(3, 0, 4, 0, 0));
    CHECK(jit.run(cpu, 4) == 0);
    cpu.set_spr(spr::kHid2, Gekko::kHid2Lsqe);
    cpu.set_gqr(0, 4u << 16);
    CHECK(jit.run(cpu, 4) == 0);
    cpu.set_gqr(0, 0);
    REQUIRE(jit.run(cpu, 4) == 4);
    CHECK(ram.read32(0x4008) == 0xBF800000);
    CHECK(ram.read32(0x400C) == 0xC0800000);
    ram.write32(0x3010, lfd(5, -8, 4));
    ram.write32(0x3014, stfd(5, 0, 4));
    REQUIRE(jit.run(cpu, 2) == 2);
    CHECK(ram.read64(0x4008) == ram.read64(0x4000));
}

// Random blocks over three pages that jump to each other every way a link can: straight on,
// both sides of a condition, counted loops, calls, returns and computed jumps, with stores into
// data, into each other's code, and into a page that holds both.
TEST_CASE("the Gekko JIT translates the code of earlier sessions before it runs") {
    if (!GekkoJit::available()) return;
    using Clock = std::chrono::steady_clock;
    const auto soon = [] { return Clock::now() + std::chrono::seconds(10); };
    Memory ram;
    // 0x3000 calls 0x3100, whose return is to 0x3008; nothing leads to 0x3200.
    const auto write_code = [&](int value) {
        ram.write32(0x3000, addi(3, 3, 1));
        ram.write32(0x3004, bl(0xFC));
        ram.write32(0x3008, addi(4, 4, 1));
        ram.write32(0x300C, b(-0xC));
        ram.write32(0x3100, addi(5, 5, value));
        ram.write32(0x3104, bclr(20, 0, false));
        ram.write32(0x3200, addi(6, 6, 1));
        ram.write32(0x3204, b(-0x204));
    };
    write_code(1);
    std::vector<KnownBlock> known;
    {
        GekkoJit jit(ram.mem1(), 1, true);
        ram.set_mem1_writes(jit.writes());
        Gekko cpu(ram);
        map_link_ram(cpu);
        CHECK_FALSE(jit.prepare(soon()));  // the game has not set its memory up
        cpu.set_pc(0x80003200u);
        std::uint32_t last = 0;
        for (const auto pc : {0x80003000u, 0x80003008u, 0x80003100u, 0x80003200u}) while (!jit.ready(pc)) {}
        REQUIRE(jit.run_chain(cpu, 8, last) == 8);
        known = jit.known_code();
        CHECK(known.size() == 4);
        CHECK(known.front().physical == 0x3200);
        CHECK(jit.prepared() == 0);
    }
    GekkoJit jit(ram.mem1(), 1, true);
    ram.set_mem1_writes(jit.writes());
    Gekko cpu(ram);
    map_link_ram(cpu);
    const auto enter = [&](std::uint32_t pc, std::uint64_t cycles) {
        std::uint32_t last = 0;
        cpu.set_pc(pc);
        for (int i = 3; i < 7; ++i) cpu.set_gpr(i, 0);
        while (!jit.ready(pc)) {}
        return jit.run_chain(cpu, cycles, last);
    };
    ram.write32(0x5000, b(0));
    REQUIRE(enter(0x80005000u, 1) == 1);
    const auto made = jit.compiled();

    SUBCASE("what it knows and finds unchanged") {
        jit.set_known_code(known);
        jit.prepare(soon());
        const auto after = jit.compiled();
        CHECK(after >= made + 4);
        REQUIRE(enter(0x80003200u, 8) == 8);
        CHECK(jit.compiled() == after);  // nothing was left to translate
        CHECK(jit.prepared_used() == 4);
        CHECK(cpu.gpr(5) == 1);
        CHECK(jit.known_code() == known);
    }
    SUBCASE("not code that has changed, until it is back") {
        write_code(2);
        jit.set_known_code(known);
        jit.prepare(soon());
        REQUIRE(enter(0x80003200u, 8) == 8);
        CHECK(cpu.gpr(5) == 2);
        write_code(1);
        for (int i = 0; i < 100; ++i) jit.prepare(soon());
        const auto after = jit.compiled();
        REQUIRE(enter(0x80003200u, 8) == 8);
        CHECK(jit.compiled() == after);
        CHECK(cpu.gpr(5) == 1);
    }
    SUBCASE("without knowing it, where the code that runs leads") {
        REQUIRE(enter(0x80003000u, 2) == 2);
        jit.prepare(soon());
        const auto after = jit.compiled();
        REQUIRE(enter(0x80003000u, 6) == 6);
        CHECK(jit.compiled() == after);
        CHECK(cpu.gpr(4) == 1);
        CHECK(cpu.gpr(5) == 1);
    }
    SUBCASE("only while there is time") {
        jit.set_known_code(known);
        CHECK(jit.prepare(Clock::now()));
        CHECK(jit.compiled() <= made + 1);
    }
    SUBCASE("code written after it was translated") {
        jit.set_known_code(known);
        jit.prepare(soon());
        write_code(7);
        for (const auto pc : {0x80003000u, 0x80003008u, 0x80003100u}) while (!jit.ready(pc)) {}
        REQUIRE(enter(0x80003200u, 8) == 8);
        CHECK(cpu.gpr(5) == 7);
    }
}

TEST_CASE("the known code goes to its file and back, and a damaged file is ignored") {
    const auto path = std::filesystem::temp_directory_path() / "ezy_known_code_test" / "a.bin";
    const std::vector<KnownBlock> blocks{{0x3000, 7, 0, 0x123456789ABCDEFull}, {0x17FFFFC, 1, 1, 5}};
    REQUIRE(save_known_code(path, blocks));
    CHECK(load_known_code(path) == blocks);
    REQUIRE(save_known_code(path, {}));
    CHECK(load_known_code(path).empty());
    REQUIRE(save_known_code(path, {{0x17FFFFC, 2, 0, 5}}));  // it leaves MEM1
    CHECK(load_known_code(path).empty());
    REQUIRE(save_known_code(path, blocks));
    std::filesystem::resize_file(path, std::filesystem::file_size(path) - 1);
    CHECK(load_known_code(path).empty());
    std::filesystem::remove_all(path.parent_path());
    CHECK(load_known_code(path).empty());
}

TEST_CASE("chains of linked blocks match the interpreter") {
    if (!GekkoJit::available()) return;
    std::uint64_t entries = 0, retired = 0, prepared = 0;
    for (unsigned seed = 1; seed <= 200; ++seed) {
        CAPTURE(seed);
        std::mt19937 rng(seed);
        const auto pick = [&](std::uint32_t n) { return static_cast<int>(rng() % n); };
        Memory ram, ref_ram;
        constexpr int kBlocks = 48;
        constexpr std::uint32_t kStep = 0x100;
        const auto at = [&](int block) { return 0x3000u + static_cast<std::uint32_t>(block) * kStep; };
        const auto put = [&](std::uint32_t& to, std::uint32_t word) {
            ram.write32(to, word);
            ref_ram.write32(to, word);
            to += 4;
        };
        for (int block = 0; block < kBlocks; ++block) {
            auto to = at(block);
            for (int n = pick(7); n > 0; --n) {
                const int d = 3 + pick(6), a = 3 + pick(6), b = 3 + pick(6), f = pick(6);
                switch (pick(14)) {
                case 0: case 1: put(to, addi(d, a, pick(200) - 100)); break;
                case 2: put(to, rlwinm(d, a, pick(32), pick(32), pick(32), pick(2) != 0)); break;
                case 3: put(to, lwz(d, 4 * pick(64), 16)); break;
                case 4: put(to, stw(d, 4 * pick(64), 16)); break;
                case 5: put(to, stb(d, pick(256), 17)); break;
                case 6: put(to, d_form(11, 4 * pick(8), a, pick(20) - 10)); break;       // cmpi
                case 7: put(to, d_form(10, 4 * pick(8), a, pick(20))); break;            // cmpli
                case 8: put(to, subf(d, a, b, pick(2) != 0, false)); break;
                case 9: put(to, stfs(f, 4 * pick(64), 16)); break;
                case 10: put(to, ps_add(f, pick(6), pick(6))); break;
                case 11: put(to, stw(24 + pick(4), 0, 20 + pick(4))); break;             // rewrites a block
                case 12: put(to, addic_(d, a, pick(9) - 4)); break;
                default: put(to, lwz(d, 1 + 4 * pick(2), 16)); break;                    // sometimes unaligned
                }
            }
            const auto to_block = [&](int other) { return static_cast<int>(at(other)) - static_cast<int>(to); };
            const int other = pick(kBlocks);
            switch (pick(8)) {
            case 0: put(to, b(to_block(other))); break;
            case 1: put(to, bl(to_block(other))); break;
            case 2: put(to, bc(pick(2) ? 12 : 4, pick(32), to_block(other))); break;
            case 3: put(to, bc(16, 0, to_block(block))); break;                          // bdnz to itself
            case 4: put(to, bc(pick(2) ? 8 : 0, pick(32), to_block(other), pick(2) != 0)); break;
            case 5: put(to, bclr(pick(2) ? 20 : 12, pick(32), pick(2) != 0)); break;
            case 6: put(to, bc(pick(2) ? 12 : 4, pick(32), 8)); put(to, addi(3, 3, 1)); break;  // a short skip
            default:
                put(to, mtspr(spr::kCtr, 28 + pick(3)));
                put(to, x_form(19, pick(2) ? 20 : 4, pick(32), 0, 528));                 // bcctr
                break;
            }
            put(to, bclr(pick(2) ? 20 : 4, pick(32), false));
            put(to, b(to_block(pick(kBlocks))));
        }
        GekkoJit jit(ram.mem1(), 1, true);
        ram.set_mem1_writes(jit.writes());
        Gekko cpu(ram), ref(ref_ram);
        map_link_ram(cpu);
        cpu.set_msr(cpu.msr() | Gekko::kMsrFp);
        for (int i = 3; i < 9; ++i) cpu.set_gpr(i, rng());
        for (int i = 0; i < 6; ++i) cpu.set_ps(i, i * 1.25, -i);
        cpu.set_gpr(16, 0x80008000u);
        cpu.set_gpr(17, 0x80000000u + at(pick(kBlocks)) + 0x80);  // beside code, on its page
        for (int i = 20; i < 24; ++i) cpu.set_gpr(i, 0x80000000u + at(pick(kBlocks)));
        for (int i = 24; i < 28; ++i) cpu.set_gpr(i, addi(3 + pick(6), 3 + pick(6), i));
        for (int i = 28; i < 31; ++i) cpu.set_gpr(i, 0x80000000u + at(pick(kBlocks)));
        cpu.set_lr(0x80000000u + at(pick(kBlocks)));
        cpu.set_ctr(5);
        cpu.set_pc(0x80003000u);
        ref.state() = cpu.state();
        for (int slice = 0; slice < 400; ++slice) {
            if (cpu.pc() - 0x80003000u >= kBlocks * kStep) break;  // nothing there: a real program would crash
            std::uint32_t last = 0, before = ref.pc();
            // As between fields, in every other program.
            if (seed % 2 && slice % 16 == 1) jit.prepare(std::chrono::steady_clock::now() + std::chrono::seconds(10));
            while (!jit.ready(cpu.pc())) {}
            const auto limit = static_cast<std::uint32_t>(1 + pick(pick(4) ? 40 : 3000));
            auto count = jit.run_chain(cpu, limit, last);
            REQUIRE(count <= limit);
            retired += count;
            const bool native = count != 0;
            if (!count) count = 1, cpu.step();
            for (std::uint32_t i = 0; i < count; ++i) before = ref.pc(), ref.step();
            if (native) CHECK(last == before);
            REQUIRE(cpu.pc() == ref.pc());
            REQUIRE(cpu.state().npc == ref.state().npc);
            REQUIRE(cpu.state().gpr == ref.state().gpr);
            REQUIRE(std::memcmp(cpu.state().fpr.data(), ref.state().fpr.data(), sizeof(ref.state().fpr)) == 0);
            REQUIRE(cpu.cr() == ref.cr());
            REQUIRE(cpu.xer() == ref.xer());
            REQUIRE(cpu.lr() == ref.lr());
            REQUIRE(cpu.ctr() == ref.ctr());
            REQUIRE(cpu.fpscr() == ref.fpscr());
        }
        CHECK(std::equal(ram.mem1().begin() + 0x3000, ram.mem1().begin() + 0x9000, ref_ram.mem1().begin() + 0x3000));
        entries += jit.entries();
        prepared += jit.prepared_used();
    }
    CHECK(prepared > 100);
    CHECK(retired > 100'000);
    MESSAGE("instructions " << retired << ", entries " << entries);
}

TEST_CASE("inline floating-point operations match the interpreter for every kind of operand") {
    if (!GekkoJit::available()) return;
    std::mt19937_64 rng(7);
    const auto pick = [&](unsigned n) { return static_cast<int>(rng() % n); };
    const auto single = [&] {
        constexpr std::uint32_t kEdges[]{0, 1, 0x007FFFFF, 0x00800000, 0x00800001, 0x3F800000, 0x3F800001, 0x7F7FFFFF,
                                         0x7F800000, 0x7F800001, 0x7FC00000, 0x33800000, 0x4B800000};
        const auto bits = pick(3) ? static_cast<std::uint32_t>(0x3F000000 + rng() % 0x01800000) : kEdges[pick(13)];
        return ezy::single_to_double(bits | static_cast<std::uint32_t>(rng() & 1) << 31);
    };
    const auto operand = [&]() -> std::uint64_t {
        constexpr std::uint64_t kEdges[]{0x380FFFFFFFFFFFFF, 0x3810000000000000, 0x380FFFFFF0000000, 0x47EFFFFFE0000000,
                                         0x47EFFFFFF0000000, 0x47DFFFFFFFFFFFFF, 0x0000000000000001, 0x7FEFFFFFFFFFFFFF,
                                         0x3FF0000010000000, 0x3FF0000008000000, 0x3FF0000007FFFFFF, 0x7FF0000000000001};
        const auto sign = rng() << 63;
        switch (pick(8)) {
        case 0: return kEdges[pick(12)] | sign;
        case 1: return 0x3FE0000000000000 + (rng() >> 11) + sign;
        case 2: return rng();
        default: return single();
        }
    };
    // fdiv, fsel (double only), fsub...; ps_sum0, ps_sum1, ps_muls0..., ps_div, ps_sel, ps_sub...
    constexpr int kScalar[]{23, 18, 20, 21, 25, 28, 29, 30, 31},
        kPair[]{10, 11, 12, 13, 14, 15, 18, 20, 21, 23, 25, 28, 29, 30, 31};
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram), ref(ram);
    for (int round = 0; round < 3000; ++round) {
        CAPTURE(round);
        const auto start = 0x3000u + 64u * static_cast<std::uint32_t>(round);
        cpu.set_pc(start);
        cpu.set_msr(Gekko::kMsrFp);
        cpu.set_fpscr((pick(4) ? 4u : 0u) | (pick(2) ? 0x82000000u : 0u) | (pick(12) ? 0u : static_cast<unsigned>(pick(4))) | static_cast<unsigned>(pick(32)) << 12);
        cpu.set_cr(static_cast<std::uint32_t>(rng()));
        for (int i = 0; i < 8; ++i)
            cpu.set_ps(i, std::bit_cast<double>(operand()), std::bit_cast<double>(operand()));
        constexpr int kOps = 6;
        for (int i = 0; i < kOps; ++i) {
            const auto reg = [&](int shift) { return static_cast<std::uint32_t>(pick(8)) << shift; };
            std::uint32_t word = reg(21) | reg(16) | reg(11) | reg(6);
            switch (pick(6)) {
            case 5: word = 63u << 26 | reg(21) | reg(11) | 12u << 1; break;  // frsp
            case 0: word = 63u << 26 | static_cast<std::uint32_t>(pick(8)) << 23 | reg(16) | reg(11) | (pick(2) ? 64u : 0u); break;
            case 1: word = 4u << 26 | static_cast<std::uint32_t>(pick(8)) << 23 | reg(16) | reg(11) | static_cast<std::uint32_t>(pick(4)) << 6; break;
            case 2: word |= 63u << 26 | static_cast<std::uint32_t>(kScalar[pick(9)]) << 1; break;
            case 3: word |= 59u << 26 | static_cast<std::uint32_t>(kScalar[1 + pick(8)]) << 1; break;
            default: word |= 4u << 26 | static_cast<std::uint32_t>(kPair[pick(15)]) << 1; break;
            }
            ram.write32(start + 4 * static_cast<std::uint32_t>(i), word);
        }
        ram.write32(start + 4 * kOps, b(4));
        ref.state() = cpu.state();
        for (int i = 0; i <= kOps; ++i) ref.step();
        REQUIRE(jit.run(cpu, 32) == kOps + 1);
        REQUIRE(std::memcmp(cpu.state().fpr.data(), ref.state().fpr.data(), sizeof(ref.state().fpr)) == 0);
        REQUIRE(cpu.fpscr() == ref.fpscr());
        REQUIRE(cpu.cr() == ref.cr());
    }
}

TEST_CASE("long blocks of paired arithmetic match the interpreter bit for bit") {
    if (!GekkoJit::available()) return;
    std::uint64_t native = 0;
    for (unsigned seed = 1; seed <= 300; ++seed) {
        CAPTURE(seed);
        std::mt19937_64 rng(seed);
        const auto pick = [&](unsigned n) { return static_cast<std::uint32_t>(rng() % n); };
        Memory ram, ref_ram;
        const auto put = [&](std::uint32_t at, std::uint32_t word) { ram.write32(at, word), ref_ram.write32(at, word); };
        // How often a value is odd: 0, in one of 16 or in one of 4.
        const unsigned odd = seed % 3 == 0 ? 0 : seed % 3 == 1 ? 16 : 4;
        const auto single = [&]() -> std::uint32_t {
            constexpr std::uint32_t kOdd[]{1, 0x007FFFFF, 0x00800000, 0x00800001, 0x7F7FFFFF, 0x7F800000, 0x7F800001, 0x7FC00000, 0x1A000000, 0x20000001};
            const auto sign = static_cast<std::uint32_t>(rng() & 1) << 31;
            if (odd && pick(odd) == 0) return kOdd[pick(10)] | sign;
            switch (pick(4)) {
            case 0: return sign;  // zeros and whole numbers, as in video
            case 1: return std::bit_cast<std::uint32_t>(static_cast<float>(static_cast<int>(pick(64)) - 32));
            default: return static_cast<std::uint32_t>(0x3C000000 + rng() % 0x07000000) | sign;
            }
        };
        constexpr std::uint32_t kCode = 0x3000, kData = 0x8000;
        for (std::uint32_t i = 0; i < 64; ++i) put(kData + 4 * i, pick(3) ? single() : static_cast<std::uint32_t>(rng()));
        // ps_div..., ps_sum0..., ps_sel; each once more for the common ones.
        constexpr std::uint32_t kPair[]{18, 20, 21, 25, 28, 29, 30, 31, 10, 11, 12, 13, 14, 15, 23, 20, 21, 25, 28, 29};
        constexpr std::uint32_t kScalar[]{18, 20, 21, 25, 28, 29, 30, 31};
        constexpr std::uint32_t kMerge[]{528, 560, 592, 624, 72, 40, 264, 136};
        const auto length = 8 + pick(50);
        for (std::uint32_t i = 0; i < length; ++i) {
            const auto r = [&](int shift) { return pick(14) << shift; };
            std::uint32_t word = 0;
            switch (pick(16)) {
            case 0: word = 56u << 26 | r(21) | 16u << 16 | pick(2) << 15 | pick(4) << 12 | 4 * pick(60); break;  // psq_l
            case 1: word = 60u << 26 | r(21) | 16u << 16 | pick(2) << 15 | pick(4) << 12 | 4 * pick(60); break;  // psq_st
            case 2: word = 48u << 26 | r(21) | 16u << 16 | 4 * pick(60); break;                                  // lfs
            case 3: word = pick(3) ? 52u << 26 | r(21) | 16u << 16 | 4 * pick(60) : 50u << 26 | r(21) | 16u << 16 | 8 * pick(30); break;  // stfs, lfd
            case 4: case 5: word = 4u << 26 | r(21) | r(16) | r(11) | kMerge[pick(8)] << 1; break;
            case 6: word = 63u << 26 | r(21) | r(11) | (pick(2) ? 72u : 12u) << 1; break;                        // fmr, frsp
            case 7: word = 63u << 26 | r(21) | r(16) | r(11) | r(6) | kScalar[pick(8)] << 1; break;
            case 8: case 9: case 10: word = 59u << 26 | r(21) | r(16) | r(11) | r(6) | kScalar[pick(8)] << 1; break;
            default: word = 4u << 26 | r(21) | r(16) | r(11) | r(6) | kPair[pick(20)] << 1; break;
            }
            put(kCode + 4 * i, word);
        }
        put(kCode + 4 * length, b(-4 * static_cast<int>(length)));  // over and over
        GekkoJit jit(ram.mem1(), 1, true);
        ram.set_mem1_writes(jit.writes());
        Gekko cpu(ram), ref(ref_ram);
        map_link_ram(cpu);
        cpu.set_msr(cpu.msr() | Gekko::kMsrFp);
        cpu.set_spr(spr::kHid2, cpu.spr(spr::kHid2) | 0xA0000000u);  // LSQE, PSE
        constexpr std::uint32_t kFormats[]{0x00000000, 0x00040004, 0x3A053A05, 0x04070407};
        for (std::size_t i = 0; i < 4; ++i) cpu.state().gqr[i] = kFormats[i];
        cpu.set_fpscr((pick(8) ? 0x82000000u : 0u) | (pick(10) ? 0u : pick(4)));
        cpu.set_gpr(16, 0x80000000u + kData);
        for (int i = 0; i < 14; ++i) {
            const auto value = [&] { return pick(12) ? std::bit_cast<double>(ezy::single_to_double(single())) : std::bit_cast<double>(0x3FE0000000000000 + (rng() >> 11)); };
            cpu.set_ps(i, value(), value());
        }
        cpu.set_pc(0x80000000u + kCode);
        ref.state() = cpu.state();
        for (int slice = 0; slice < 12; ++slice) {
            while (!jit.ready(cpu.pc())) {}
            std::uint32_t last = 0;
            auto count = jit.run_chain(cpu, 300, last);
            native += count;
            if (!count) count = 1, cpu.step();
            for (std::uint32_t i = 0; i < count; ++i) ref.step();
            REQUIRE(cpu.pc() == ref.pc());
            for (std::size_t i = 0; i < 14; ++i) {
                CAPTURE(i);
                REQUIRE(std::memcmp(&cpu.state().fpr[i], &ref.state().fpr[i], sizeof(ref.state().fpr[i])) == 0);
            }
            REQUIRE(cpu.fpscr() == ref.fpscr());
        }
        REQUIRE(std::equal(ram.mem1().begin() + kData, ram.mem1().begin() + kData + 0x200, ref_ram.mem1().begin() + kData));
    }
    CHECK(native > 200'000);
}

TEST_CASE("Gekko JIT runs a block up to the first instruction whose unit is switched off") {
    if (!GekkoJit::available()) return;
    // The OS leaves the FPU off in a thread until it uses it. The branch skips the only use.
    for (const bool tracked : {false, true}) {
        CAPTURE(tracked);
        Memory ram;
        GekkoJit jit(ram.mem1(), 1, tracked);
        Gekko cpu(ram);
        cpu.set_msr(Gekko::kMsrDr | Gekko::kMsrIr);
        for (const auto [upper, lower] : {std::pair{spr::kDbat0u, spr::kDbat0l}, std::pair{spr::kIbat0u, spr::kIbat0l}}) {
            cpu.set_spr(upper, 0x800001FFu);
            cpu.set_spr(lower, 2);
        }
        std::uint32_t at = 0x3000;
        for (const auto word : {li(3, 1), li(4, 2), fadd(1, 2, 3), li(5, 3), b(0)}) ram.write32(at, word), at += 4;
        const auto run = [&](std::uint32_t pc) {
            cpu.set_pc(pc);
            std::uint32_t last = 0;
            return jit.run_chain(cpu, 3, last);
        };
        cpu.set_ps(2, 1.5, 0);
        cpu.set_ps(3, 2.0, 0);
        CHECK(run(0x80003000) == 2);
        CHECK(cpu.pc() == 0x80003008);
        CHECK(cpu.gpr(4) == 2);
        CHECK(run(0x80003008) == 0);  // step() raises the exception
        CHECK(cpu.pc() == 0x80003008);
        // With the FPU on everything runs again.
        cpu.set_msr(Gekko::kMsrDr | Gekko::kMsrIr | Gekko::kMsrFp);
        CHECK(run(0x80003000) >= 2);
        if (cpu.pc() == 0x80003008) CHECK(run(0x80003008) > 0);
        CHECK(cpu.ps0(1) == 3.5);
    }
}

TEST_CASE("Gekko JIT stores the low word of a register with stfiwx") {
    if (!GekkoJit::available()) return;
    Memory ram;
    GekkoJit jit(ram.mem1());
    Gekko cpu(ram);
    cpu.set_msr(Gekko::kMsrFp | Gekko::kMsrDr);
    cpu.set_spr(spr::kDbat0u, 0x800001FFu);
    cpu.set_spr(spr::kDbat0l, 2);
    cpu.set_gpr(4, 0x80004000u);
    cpu.set_gpr(5, 8);
    cpu.set_ps(1, std::bit_cast<double>(0xFFF80000DEADBEEFULL), 0);
    ram.write32(0x3000, x_form(31, 1, 4, 5, 983));
    ram.write32(0x3004, x_form(31, 1, 0, 4, 983));
    cpu.set_pc(0x3000);
    REQUIRE(jit.run(cpu, 2) == 2);
    CHECK(ram.read32(0x4008) == 0xDEADBEEF);
    CHECK(ram.read32(0x4000) == 0xDEADBEEF);
    CHECK(ram.read32(0x400C) == 0);
}
