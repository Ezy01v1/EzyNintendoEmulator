#include <doctest/doctest.h>

#include <cstdint>
#include <initializer_list>
#include <utility>

#include "gc/memory.hpp"
#include "ppc_asm.hpp"

using namespace ppc;
using ezy::gc::Gekko;
using ezy::gc::GekkoError;
namespace spr = ezy::gc::spr;

namespace {

constexpr std::uint32_t kEe = Gekko::kMsrEe, kPr = Gekko::kMsrPr, kMe = Gekko::kMsrMe, kIp = Gekko::kMsrIp,
                        kIr = Gekko::kMsrIr, kDr = Gekko::kMsrDr;

// The BATs the GameCube IPL leaves (and the HLE boot will set): 256 MiB of RAM at
// 0x80000000 (cached) and at 0xC0000000 (uncached), instructions only at 0x80000000.
void boot_bats(Gekko& cpu) {
    cpu.set_spr(spr::kIbat0u, 0x80001FFF);
    cpu.set_spr(spr::kIbat0l, 0x00000002);
    cpu.set_spr(spr::kDbat0u, 0x80001FFF);
    cpu.set_spr(spr::kDbat0l, 0x00000002);
    cpu.set_spr(spr::kDbat1u, 0xC0001FFF);
    cpu.set_spr(spr::kDbat1l, 0x0000002A);  // WIMG = I+G, read/write
}

// Loads a program at physical `at` and starts it at virtual `pc`.
void load_at(GekkoFixture& f, std::uint32_t at, std::uint32_t pc, std::initializer_list<std::uint32_t> words) {
    f.load(words, at);
    f.cpu.set_pc(pc);
}

}  // namespace

TEST_CASE("BAT translation maps 0x80000000 and 0xC0000000 to physical 0") {
    GekkoFixture f;
    auto& cpu = f.cpu;

    // Translation off: identity.
    boot_bats(cpu);
    CHECK(cpu.translate(0x80001234, false, false) == 0x80001234u);
    CHECK(cpu.translate(0x90001234, true, false) == 0x90001234u);

    cpu.set_msr(kIr | kDr);
    CHECK(cpu.translate(0x80001234, false, false) == 0x1234u);
    CHECK(cpu.translate(0xC0001234, false, true) == 0x1234u);
    CHECK(cpu.translate(0x8FFFFFFC, false, false) == 0x0FFFFFFCu);
    CHECK(cpu.translate(0x80001234, true, false) == 0x1234u);
    CHECK_FALSE(cpu.translate(0xC0001234, true, false).has_value());  // no IBAT there
    CHECK_FALSE(cpu.translate(0x90000000, false, false).has_value());
    CHECK_FALSE(cpu.translate(0x7FFFFFFC, false, false).has_value());

    // Only IR or only DR: the other side stays physical.
    cpu.set_msr(kDr);
    CHECK(cpu.translate(0x90000000, true, false) == 0x90000000u);
    CHECK_FALSE(cpu.translate(0x90000000, false, false).has_value());

    // A 128 KiB block (BL = 0) at 0xE0000000, supervisor only.
    cpu.set_spr(spr::kDbat0u + 4, 0xE0000002);
    cpu.set_spr(spr::kDbat0u + 5, 0x00400002);
    CHECK(cpu.translate(0xE001FFFC, false, false) == 0x0041FFFCu);
    CHECK_FALSE(cpu.translate(0xE0020000, false, false).has_value());
    // A read-only block (PP = 01) for user and supervisor at 0xD0000000.
    cpu.set_spr(spr::kDbat0u + 6, 0xD0000003);
    cpu.set_spr(spr::kDbat0u + 7, 0x00500001);
    CHECK(cpu.translate(0xD0000010, false, false) == 0x00500010u);
    CHECK_FALSE(cpu.translate(0xD0000010, false, true).has_value());
    // In user mode (MSR[PR]) only the Vp blocks match.
    cpu.set_msr(kDr | kPr);
    CHECK_FALSE(cpu.translate(0xE0000000, false, false).has_value());
    CHECK(cpu.translate(0xD0000010, false, false) == 0x00500010u);

    // A program at virtual 0x80003000 runs through the IBAT and accesses memory through both
    // DBATs.
    f.bus.write32(0x10, 0xDEADBEEF);
    cpu.set_msr(kIr | kDr);
    cpu.set_gpr(4, 0xC0000000);
    load_at(f, 0x3000, 0x80003000, {lwz(3, 0x10, 4), stw(3, 0x20, 4), lis(5, 0x8000), lwz(6, 0x20, 5)});
    f.run(4);
    CHECK(cpu.gpr(3) == 0xDEADBEEF);
    CHECK(f.bus.read32(0x20) == 0xDEADBEEF);
    CHECK(cpu.gpr(6) == 0xDEADBEEF);
    CHECK(cpu.pc() == 0x80003010);
}

TEST_CASE("an address no BAT covers raises DSI with DAR and DSISR") {
    GekkoFixture f;
    auto& cpu = f.cpu;
    boot_bats(cpu);
    const std::uint32_t msr = kIr | kDr | kMe;

    // A load with update: nothing is written, not even rA.
    cpu.set_msr(msr);
    cpu.set_gpr(3, 7);
    load_at(f, 0x3000, 0x80003000, {lis(4, 0x9000), lwzu(3, 4, 4), stw(3, 0, 4)});
    f.run(2);
    CHECK(cpu.pc() == 0x300);
    CHECK(cpu.spr(spr::kSrr0) == 0x80003004);
    CHECK(cpu.spr(spr::kSrr1) == msr);
    CHECK(cpu.spr(spr::kDar) == 0x90000004);
    CHECK(cpu.spr(spr::kDsisr) == 0x40000000);  // no translation found
    CHECK(cpu.msr() == kMe);
    CHECK(cpu.gpr(3) == 7);
    CHECK(cpu.gpr(4) == 0x90000000);

    // A store also sets DSISR's store bit.
    cpu.set_msr(msr);
    cpu.set_pc(0x80003008);
    f.run(1);
    CHECK(cpu.pc() == 0x300);
    CHECK(cpu.spr(spr::kSrr0) == 0x80003008);
    CHECK(cpu.spr(spr::kDar) == 0x90000000);
    CHECK(cpu.spr(spr::kDsisr) == 0x42000000);

    // A store to a read-only block is a protection violation.
    cpu.set_spr(spr::kDbat0u + 6, 0xD0000003);
    cpu.set_spr(spr::kDbat0u + 7, 0x00500001);
    cpu.set_msr(msr);
    cpu.set_gpr(4, 0xD0000000);
    cpu.set_pc(0x80003008);
    f.run(1);
    CHECK(cpu.pc() == 0x300);
    CHECK(cpu.spr(spr::kDar) == 0xD0000000);
    CHECK(cpu.spr(spr::kDsisr) == 0x0A000000);
    CHECK(f.bus.read32(0x00500000) == 0);
}

namespace {
// A page table of 64 KiB at 0x20000 and one page: VSID 0x123456 for segment 7.
constexpr std::uint32_t kTable = 0x20000, kVsid = 0x123456;
// Writes the entry of `ea` into slot `slot` of its group (the secondary one if asked).
std::uint32_t map_page(GekkoFixture& f, std::uint32_t ea, std::uint32_t page, bool secondary = false, std::uint32_t slot = 0) {
    std::uint32_t hash = (kVsid & 0x7FFFF) ^ ((ea >> 12) & 0xFFFF);
    if (secondary) hash = ~hash;
    const std::uint32_t at = kTable + ((hash << 6) & 0xFFC0) + slot * 8;
    f.bus.write32(at, 0x80000000 | (kVsid << 7) | (secondary ? 0x40u : 0u) | ((ea >> 22) & 0x3F));
    f.bus.write32(at + 4, page);
    return at + 4;
}
void use_pages(GekkoFixture& f, std::uint32_t segment = kVsid) {
    boot_bats(f.cpu);
    f.cpu.set_spr(spr::kSdr1, kTable);
    f.cpu.state().sr[7] = segment;
    f.cpu.set_msr(kIr | kDr | kMe);
}
constexpr std::uint32_t tlbie(int rb) { return (31u << 26) | (static_cast<std::uint32_t>(rb) << 11) | (306u << 1); }
}  // namespace

TEST_CASE("pages translate what no BAT maps, with their R and C bits") {
    GekkoFixture f;
    use_pages(f);
    const std::uint32_t pte = map_page(f, 0x7E345000, 0x00041000 | 2);
    f.bus.write32(0x41678, 0xCAFEF00D);
    f.cpu.set_gpr(4, 0x7E345678);
    CHECK(f.cpu.translate(0x7E345678, false, true) == 0x41678u);
    CHECK_FALSE(f.cpu.translate_block(0x7E345678, false, false).has_value());
    CHECK(f.bus.read32(pte) == 0x00041002);  // looking changes nothing
    load_at(f, 0x3000, 0x80003000, {lwz(3, 0, 4), stw(3, 4, 4)});
    f.run(1);
    CHECK(f.cpu.gpr(3) == 0xCAFEF00D);
    CHECK(f.bus.read32(pte) == 0x00041102);  // R
    f.run(1);
    CHECK(f.bus.read32(0x4167C) == 0xCAFEF00D);
    CHECK(f.bus.read32(pte) == 0x00041182);  // R and C

    // The last slot of the secondary group.
    map_page(f, 0x7E346000, 0x00050000 | 2, true, 7);
    CHECK(f.cpu.translate(0x7E346010, false, false) == 0x50010u);
    // A page that is not there: DSI, and the handler can map it and retry.
    f.cpu.set_gpr(4, 0x7E347000);
    f.cpu.set_pc(0x80003004);
    f.run(1);
    CHECK(f.cpu.pc() == 0x300);
    CHECK(f.cpu.spr(spr::kDar) == 0x7E347004);
    CHECK(f.cpu.spr(spr::kDsisr) == 0x42000000);
    map_page(f, 0x7E347000, 0x00060000 | 2);
    f.cpu.set_msr(kIr | kDr | kMe);
    f.cpu.set_pc(f.cpu.spr(spr::kSrr0));
    f.run(1);
    CHECK(f.bus.read32(0x60004) == 0xCAFEF00D);
}

TEST_CASE("the TLB keeps a page until tlbie") {
    GekkoFixture f;
    use_pages(f);
    const std::uint32_t pte = map_page(f, 0x7E345000, 0x00041000 | 2);
    f.bus.write32(0x41000, 1);
    f.bus.write32(0x42000, 2);
    f.cpu.set_gpr(4, 0x7E345000);
    load_at(f, 0x3000, 0x80003000, {lwz(3, 0, 4), lwz(5, 0, 4), tlbie(4), lwz(6, 0, 4)});
    f.run(1);
    f.bus.write32(pte, 0x00042000 | 2);
    f.run(3);
    CHECK(f.cpu.gpr(3) == 1);
    CHECK(f.cpu.gpr(5) == 1);
    CHECK(f.cpu.gpr(6) == 2);
}

TEST_CASE("page protection follows the segment's keys") {
    // {segment bits, PP, load allowed, store allowed} for the supervisor.
    struct Case { std::uint32_t key, pp; bool load, store; };
    for (const auto& c : {Case{0, 0, true, true}, Case{0, 1, true, true}, Case{0, 2, true, true}, Case{0, 3, true, false},
                          Case{0x40000000, 0, false, false}, Case{0x40000000, 1, true, false},
                          Case{0x40000000, 2, true, true}, Case{0x40000000, 3, true, false},
                          Case{0x20000000, 0, true, true}}) {
        CAPTURE(c.key);
        CAPTURE(c.pp);
        GekkoFixture f;
        use_pages(f, kVsid | c.key);
        const std::uint32_t pte = map_page(f, 0x7E345000, 0x00041000 | c.pp);
        f.cpu.set_gpr(4, 0x7E345000);
        CHECK(f.cpu.translate(0x7E345000, false, false).has_value() == c.load);
        CHECK(f.cpu.translate(0x7E345000, false, true).has_value() == c.store);
        load_at(f, 0x3000, 0x80003000, {stw(3, 0, 4)});
        f.run(1);
        CHECK(f.cpu.pc() == (c.store ? 0x80003004u : 0x300u));
        if (!c.store) CHECK(f.cpu.spr(spr::kDsisr) == 0x0A000000);
        CHECK(((f.bus.read32(pte) & 0x80) != 0) == c.store);
    }
}

TEST_CASE("code runs from pages, and not from a no-execute segment") {
    GekkoFixture f;
    use_pages(f);
    map_page(f, 0x7E345000, 0x00003000 | 2);
    load_at(f, 0x3000, 0x7E345000, {addi(3, 0, 5), addi(3, 3, 1)});
    f.run(2);
    CHECK(f.cpu.gpr(3) == 6);
    CHECK(f.cpu.pc() == 0x7E345008);
    f.cpu.state().sr[7] |= 0x10000000;
    CHECK_FALSE(f.cpu.translate(0x7E345000, true, false).has_value());
    f.cpu.set_pc(0x7E345000);
    f.run(1);
    CHECK(f.cpu.pc() == 0x400);
    CHECK((f.cpu.spr(spr::kSrr1) & 0x78000000) == 0x10000000);
}

TEST_CASE("a fetch no IBAT covers raises ISI") {
    GekkoFixture f;
    auto& cpu = f.cpu;
    boot_bats(cpu);
    cpu.set_msr(kIr | kDr | kMe | kIp);
    load_at(f, 0x3000, 0x80003000, {ba(0x10000)});  // lands at 0x10000: no IBAT
    f.run(2);
    CHECK(cpu.pc() == 0xFFF00400);  // MSR[IP] selects the high vectors
    CHECK(cpu.spr(spr::kSrr0) == 0x00010000);
    CHECK(cpu.spr(spr::kSrr1) == (0x40000000 | kIr | kDr | kMe | kIp));
    CHECK(cpu.msr() == (kMe | kIp));
}

TEST_CASE("external interrupt waits for MSR[EE]") {
    GekkoFixture f;
    auto& cpu = f.cpu;
    cpu.set_msr(0);
    cpu.set_external_interrupt(true);
    f.load({li(3, 0x3100), mtspr(spr::kSrr0, 3), li(4, 0), ori(4, 4, 0x8000), mtspr(spr::kSrr1, 4), rfi()});
    f.load({li(5, 1)}, 0x3100);
    f.load({li(6, 2)}, 0x500);
    cpu.set_pc(GekkoFixture::kProgram);

    f.run(6);  // with EE = 0 the level is ignored
    CHECK(cpu.pc() == 0x3100);
    CHECK(cpu.msr() == kEe);

    f.run(1);  // taken before li r5 runs
    CHECK(cpu.pc() == 0x500);
    CHECK(cpu.spr(spr::kSrr0) == 0x3100);
    CHECK(cpu.spr(spr::kSrr1) == kEe);
    CHECK((cpu.msr() & kEe) == 0);
    CHECK(cpu.gpr(5) == 0);

    // The handler runs with EE off although the line is still high.
    f.run(1);
    CHECK(cpu.gpr(6) == 2);
    CHECK(cpu.pc() == 0x504);
}

TEST_CASE("decrementer raises its exception on the 0 to negative transition") {
    GekkoFixture f;
    auto& cpu = f.cpu;
    cpu.set_msr(kEe);
    cpu.set_spr(spr::kDec, 2);
    f.load({ori(0, 0, 0), ori(0, 0, 0), ori(0, 0, 0), ori(0, 0, 0)});

    cpu.advance_timebase(2);  // DEC reaches 0: no exception yet
    CHECK(cpu.spr(spr::kDec) == 0);
    f.run(1);
    CHECK(cpu.pc() == 0x3004);

    cpu.advance_timebase(1);  // 0 -> -1
    CHECK(cpu.spr(spr::kDec) == 0xFFFFFFFF);
    f.run(1);
    CHECK(cpu.pc() == 0x900);
    CHECK(cpu.spr(spr::kSrr0) == 0x3004);
    CHECK(cpu.spr(spr::kSrr1) == kEe);
    CHECK(cpu.spr(spr::kTbl) == 3);

    // Taken once: counting further below zero raises nothing new.
    cpu.set_pc(0x3008);
    cpu.set_msr(kEe);
    cpu.advance_timebase(5);
    f.run(1);
    CHECK(cpu.pc() == 0x300C);

    // With EE off the request waits for EE.
    cpu.set_msr(0);
    cpu.set_spr(spr::kDec, 1);
    cpu.set_pc(0x3000);
    cpu.advance_timebase(3);
    f.run(1);
    CHECK(cpu.pc() == 0x3004);
    cpu.set_msr(kEe);
    f.run(1);
    CHECK(cpu.pc() == 0x900);
    CHECK(cpu.spr(spr::kSrr0) == 0x3004);

    // A large step that crosses zero also counts.
    cpu.set_msr(kEe);
    cpu.set_spr(spr::kDec, 0x7FFFFFFF);
    cpu.set_pc(0x3000);
    cpu.advance_timebase(0x80000000ULL);
    f.run(1);
    CHECK(cpu.pc() == 0x900);

    // mtspr DEC that sets bit 0 from 0 to 1 requests the exception too.
    cpu.set_msr(0);
    cpu.set_spr(spr::kDec, 5);
    cpu.set_gpr(3, 0x80000000);
    f.load({mtspr(spr::kDec, 3), ori(0, 0, 0)});
    f.run(1);
    cpu.set_msr(kEe);
    f.run(1);
    CHECK(cpu.pc() == 0x900);
    CHECK(cpu.spr(spr::kSrr0) == 0x3004);

    // The time base carries from TBL into TBU.
    cpu.set_spr(spr::kTblWrite, 0xFFFFFFFF);
    cpu.set_spr(spr::kTbuWrite, 0x00000010);
    cpu.advance_timebase(2);
    CHECK(cpu.spr(spr::kTbl) == 1);
    CHECK(cpu.spr(spr::kTbu) == 0x11);
}

TEST_CASE("sc, rfi, mtmsr, mfspr and mtspr of HID, SPRG, BAT, DEC, TB") {
    GekkoFixture f;
    auto& cpu = f.cpu;

    // sc: SRR0 = the next instruction; rfi returns there and restores MSR.
    cpu.set_msr(kEe | kMe);
    f.load({sc()});
    f.load({rfi()}, 0xC00);
    cpu.set_pc(GekkoFixture::kProgram);
    f.run(1);
    CHECK(cpu.pc() == 0xC00);
    CHECK(cpu.spr(spr::kSrr0) == 0x3004);
    CHECK(cpu.spr(spr::kSrr1) == (kEe | kMe));
    CHECK(cpu.msr() == kMe);
    f.run(1);
    CHECK(cpu.pc() == 0x3004);
    CHECK(cpu.msr() == (kEe | kMe));

    // With MSR[IP] the vector is at 0xFFF00C00.
    cpu.set_msr(kIp | kMe);
    f.exec(sc());
    CHECK(cpu.pc() == 0xFFF00C00);
    CHECK(cpu.msr() == (kIp | kMe));

    // mtmsr / mfmsr.
    cpu.set_msr(0);
    cpu.set_gpr(3, kMe | kIp | Gekko::kMsrFp);
    f.load({mtmsr(3), mfmsr(4)});
    f.run(2);
    CHECK(cpu.msr() == (kMe | kIp | Gekko::kMsrFp));
    CHECK(cpu.gpr(4) == cpu.msr());
    cpu.set_msr(0);

    // Every stored SPR reads back what mtspr wrote (HID0's self-clearing bits: own test; DMAL
    // starts the locked-cache DMA: test_memory.cpp).
    const int stored[] = {spr::kLr,    spr::kCtr,   spr::kDsisr, spr::kDar,  spr::kSrr0, spr::kSrr1,
                          spr::kSprg0, spr::kSprg0 + 1, spr::kSprg0 + 2, spr::kSprg0 + 3, spr::kHid1,
                          spr::kHid2,  spr::kHid4,  spr::kWpar,  spr::kDmaU, spr::kL2cr};
    std::uint32_t value = 0x10203040;
    for (const int n : stored) {
        CAPTURE(n);
        cpu.set_gpr(3, value);
        f.load({mtspr(n, 3), mfspr(4, n)});
        f.run(2);
        CHECK(cpu.gpr(4) == value);
        CHECK(cpu.spr(n) == value);
        value += 0x01010101;
    }
    for (int n = 0; n < 8; ++n) {
        CAPTURE(n);
        cpu.set_gpr(3, 0x1000 + static_cast<std::uint32_t>(n));
        f.load({mtspr(spr::kIbat0u + n, 3), mfspr(4, spr::kIbat0u + n), mtspr(spr::kDbat0u + n, 3),
                mfspr(5, spr::kDbat0u + n), mtspr(spr::kGqr0 + n, 3), mfspr(6, spr::kGqr0 + n)});
        f.run(6);
        CHECK(cpu.gpr(4) == 0x1000 + static_cast<std::uint32_t>(n));
        CHECK(cpu.gpr(5) == 0x1000 + static_cast<std::uint32_t>(n));
        CHECK(cpu.gpr(6) == 0x1000 + static_cast<std::uint32_t>(n));
    }

    // XER keeps SO, OV, CA and the byte count.
    cpu.set_gpr(3, 0xFFFFFFFF);
    f.load({mtspr(spr::kXer, 3), mfspr(4, spr::kXer)});
    f.run(2);
    CHECK(cpu.gpr(4) == 0xE000007F);

    // PVR is read-only and identifies the Gekko.
    f.exec(mfspr(4, spr::kPvr));
    CHECK(cpu.gpr(4) == 0x00083214);

    // DEC and the time base (written through 284/285, read with mftb).
    cpu.set_gpr(3, 0x89ABCDEF);
    cpu.set_gpr(4, 0x01234567);
    cpu.set_gpr(5, 1000);
    f.load({mtspr(spr::kTblWrite, 3), mtspr(spr::kTbuWrite, 4), mftb(6, spr::kTbl), mftb(7, spr::kTbu),
            mtspr(spr::kDec, 5), mfspr(8, spr::kDec), mfspr(9, spr::kTbl)});
    f.run(7);
    CHECK(cpu.gpr(6) == 0x89ABCDEF);
    CHECK(cpu.gpr(7) == 0x01234567);
    CHECK(cpu.gpr(8) == 1000);
    CHECK(cpu.gpr(9) == 0x89ABCDEF);

    // Segment registers are stored.
    cpu.set_gpr(3, 0x20000005);
    cpu.set_gpr(4, 0xE0000000);
    f.load({mtsr(3, 3), mfsr(5, 3), mtsrin(3, 4), mfsrin(6, 4)});
    f.run(4);
    CHECK(cpu.gpr(5) == 0x20000005);
    CHECK(cpu.gpr(6) == 0x20000005);

    // An SPR the Gekko core does not model stops with the pc and the word.
    const std::uint32_t word = mfspr(4, 1013);  // DABR
    f.load({word});
    try {
        f.run(1);
        FAIL("expected GekkoError");
    } catch (const GekkoError& e) {
        CHECK(e.pc == GekkoFixture::kProgram);
        CHECK(e.word_or_address == word);
    }
    CHECK_THROWS_AS(cpu.set_spr(spr::kPvr, 0), GekkoError);
}

TEST_CASE("traps and privileged instructions raise program exceptions") {
    GekkoFixture f;
    auto& cpu = f.cpu;

    cpu.set_gpr(3, 1);
    cpu.set_gpr(4, 2);
    cpu.set_msr(kMe);
    f.load({twi(4, 3, 0), tw(31, 3, 4)});  // no trap (1 != 0), then an unconditional trap
    f.run(2);
    CHECK(cpu.pc() == 0x700);
    CHECK(cpu.spr(spr::kSrr0) == 0x3004);
    CHECK(cpu.spr(spr::kSrr1) == (0x00020000 | kMe));  // SRR1[14]: trap

    f.load({tw(16, 3, 4), tw(2, 4, 3), tw(8, 4, 3)});  // lt: yes
    f.run(1);
    CHECK(cpu.pc() == 0x700);
    f.load({tw(2, 4, 3), tw(1, 3, 4), tw(8, 4, 3)});  // ltu: no, gtu: no, gt: yes
    f.run(3);
    CHECK(cpu.pc() == 0x700);
    CHECK(cpu.spr(spr::kSrr0) == 0x3008);

    // Supervisor-only instructions in user mode.
    cpu.set_msr(kPr | kMe);
    f.exec(mfmsr(3));
    CHECK(cpu.pc() == 0x700);
    CHECK(cpu.spr(spr::kSrr1) == (0x00040000 | kPr | kMe));  // SRR1[13]: privileged
    cpu.set_msr(kPr);
    f.exec(mtspr(spr::kSprg0, 3));
    CHECK(cpu.pc() == 0x700);
    // LR, CTR and XER are user-level.
    cpu.set_msr(kPr);
    f.exec(mtspr(spr::kLr, 3));
    CHECK(cpu.pc() == 0x3004);
}

TEST_CASE("lmw with an unaligned address raises alignment") {
    GekkoFixture f;
    auto& cpu = f.cpu;
    cpu.set_msr(kMe);
    cpu.set_gpr(4, 0x1002);
    cpu.set_gpr(29, 0x77);
    f.exec(lmw(29, 0, 4));
    CHECK(cpu.pc() == 0x600);
    CHECK(cpu.spr(spr::kSrr0) == 0x3000);
    CHECK(cpu.spr(spr::kDar) == 0x1002);
    // DSISR: D-form, opcode bits 1-4 (0111) in 18-21, rD in 22-26, rA in 27-31.
    CHECK(cpu.spr(spr::kDsisr) == ((7u << 10) | (29u << 5) | 4u));
    CHECK(cpu.gpr(29) == 0x77);
}

TEST_CASE("dcbz_l needs the locked cache enabled in HID2") {
    GekkoFixture f;
    auto& cpu = f.cpu;
    f.bus.write32(0x1000, 0xFFFFFFFF);
    cpu.set_gpr(4, 0x1000);
    f.exec(dcbz_l(0, 4));
    CHECK(cpu.pc() == 0x700);
    CHECK((cpu.spr(spr::kSrr1) & 0x00080000) != 0);  // SRR1[12]: illegal instruction
    CHECK(f.bus.read32(0x1000) == 0xFFFFFFFF);

    // With HID2[LCE] but the data cache off (HID0[DCE] = 0): alignment, as dcbz.
    cpu.set_msr(0);
    cpu.set_spr(spr::kHid2, 0x10000000);  // HID2[LCE]
    f.exec(dcbz_l(0, 4));
    CHECK(cpu.pc() == 0x600);
    CHECK(cpu.spr(spr::kDar) == 0x1000);
    CHECK(f.bus.read32(0x1000) == 0xFFFFFFFF);

    cpu.set_msr(0);
    cpu.set_spr(spr::kHid0, Gekko::kHid0Dce);
    f.exec(dcbz_l(0, 4));
    CHECK(cpu.pc() == 0x3004);
    CHECK(f.bus.read32(0x1000) == 0);

    // LCE is checked before DCE: without LCE it is illegal even with the cache off.
    cpu.set_spr(spr::kHid0, 0);
    cpu.set_spr(spr::kHid2, 0);
    f.exec(dcbz_l(0, 4));
    CHECK(cpu.pc() == 0x700);
}

TEST_CASE("HID0 flash-invalidate bits clear themselves after a write") {
    GekkoFixture f;
    auto& cpu = f.cpu;
    // The SDK's ICFlashInvalidate sets ICFI in a read-modify-write of HID0; the bit (and
    // DCFI) reads back as 0, so a later read-modify-write does not invalidate again.
    cpu.set_gpr(3, 0x0011C464 | Gekko::kHid0Icfi | Gekko::kHid0Dcfi);
    f.load({mtspr(spr::kHid0, 3), mfspr(4, spr::kHid0)});
    f.run(2);
    CHECK(cpu.gpr(4) == (0x0011C464u & ~(Gekko::kHid0Icfi | Gekko::kHid0Dcfi)));
    CHECK(cpu.spr(spr::kHid0) == cpu.gpr(4));
    CHECK((cpu.spr(spr::kHid0) & Gekko::kHid0Dce) != 0);
    cpu.set_spr(spr::kHid0, Gekko::kHid0Ice | Gekko::kHid0Icfi);
    CHECK(cpu.spr(spr::kHid0) == Gekko::kHid0Ice);
}

TEST_CASE("dcbz raises alignment while the data cache is off") {
    GekkoFixture f;
    auto& cpu = f.cpu;
    f.bus.write32(0x1020, 0xFFFFFFFF);
    cpu.set_gpr(4, 0x1000);
    cpu.set_gpr(5, 0x24);
    // HID0 = 0 after reset: DCE off (the IPL turns it on; so will the HLE boot).
    f.exec(dcbz(4, 5));
    CHECK(cpu.pc() == 0x600);
    CHECK(cpu.spr(spr::kSrr0) == 0x3000);
    CHECK(cpu.spr(spr::kDar) == 0x1024);
    // DSISR, X-form: xo 1014 bits 29-30 (10) in 15-16, bit 25 (1) in 17, bits 21-24 (1111) in
    // 18-21; rA in 27-31.
    CHECK(cpu.spr(spr::kDsisr) == ((2u << 15) | (1u << 14) | (15u << 10) | 4u));
    CHECK(f.bus.read32(0x1020) == 0xFFFFFFFF);

    cpu.set_msr(0);
    cpu.set_spr(spr::kHid0, Gekko::kHid0Dce | Gekko::kHid0Ice);
    f.exec(dcbz(4, 5));
    CHECK(cpu.pc() == 0x3004);
    CHECK(f.bus.read32(0x1020) == 0);
}

TEST_CASE("bcctr that decrements CTR (an invalid form) stops emulation") {
    GekkoFixture f;
    auto& cpu = f.cpu;
    cpu.set_ctr(0x5000);
    // BO = 16 (decrement CTR, branch if != 0, ignore the condition): undefined for bcctr.
    const std::uint32_t word = bcctr(16, 0);
    f.load({word});
    try {
        f.run(1);
        FAIL("expected GekkoError");
    } catch (const GekkoError& e) {
        CHECK(e.pc == GekkoFixture::kProgram);
        CHECK(e.word_or_address == word);
    }
    CHECK(cpu.pc() == GekkoFixture::kProgram);
    CHECK(cpu.ctr() == 0x5000);
}

TEST_CASE("bus() reaches guest memory by physical address without touching the CPU") {
    GekkoFixture f;
    auto& cpu = f.cpu;
    cpu.set_msr(kDr);  // translation on, no BATs: a CPU access would DSI
    cpu.set_pc(0x4000);
    cpu.bus().write32(0x2000, 0x12345678);
    CHECK(cpu.bus().read32(0x2000) == 0x12345678);
    CHECK(f.bus.read32(0x2000) == 0x12345678);
    CHECK(cpu.pc() == 0x4000);
    CHECK(cpu.msr() == kDr);
    CHECK(!cpu.translate(0x2000, false, false).has_value());
}

TEST_CASE("an unimplemented opcode throws GekkoError with the pc and the word") {
    GekkoFixture f;
    auto& cpu = f.cpu;
    for (const std::uint32_t word : {0x00000000u, 0x04000000u, 0x7C000002u, 0x4C000002u}) {
        CAPTURE(word);
        f.load({word});
        try {
            f.run(1);
            FAIL("expected GekkoError");
        } catch (const GekkoError& e) {
            CHECK(e.pc == GekkoFixture::kProgram);
            CHECK(e.word_or_address == word);
        }
        CHECK(cpu.pc() == GekkoFixture::kProgram);  // nothing ran
    }
}

TEST_CASE("reset leaves the CPU at the system reset vector") {
    GekkoFixture f;
    auto& cpu = f.cpu;
    cpu.set_gpr(3, 5);
    f.bus.write32(0xFFF00100, ori(0, 0, 0));  // the flat bus wraps the high vectors
    cpu.reset();
    CHECK(cpu.pc() == 0xFFF00100);
    CHECK(cpu.msr() == kIp);
    CHECK(cpu.gpr(3) == 0);
    CHECK(cpu.spr(spr::kPvr) == 0x00083214);
    CHECK(f.run(1) == 1);
}

TEST_CASE("the performance monitor SPRs are stored, and their user-level copies read them") {
    GekkoFixture f;
    auto& cpu = f.cpu;
    // MMCR0, PMC1, PMC2, SIA, MMCR1, PMC3, PMC4 (952..958): mtspr stores, mfspr reads back.
    // The MMCRs take values that select no event and enable no interrupt: MMCR0 = DIS (freeze
    // the counters) and a threshold, MMCR1 = its reserved low bits.
    const std::uint32_t values[spr::kPerfMonitorCount] = {0x803F0000, 0x80000111, 0x80000222, 0x80000333,
                                                          0x00000444, 0x80000555, 0x80000666};
    for (int i = 0; i < spr::kPerfMonitorCount; ++i) {
        CAPTURE(i);
        const std::uint32_t value = values[i];
        cpu.set_gpr(3, value);
        f.load({mtspr(spr::kMmcr0 + i, 3), mfspr(4, spr::kMmcr0 + i), mfspr(5, spr::kUmmcr0 + i)});
        f.run(3);
        CHECK(cpu.gpr(4) == value);
        CHECK(cpu.gpr(5) == value);  // UMMCR0 ... UPMC4 (936..942)
    }
    // Counting is not modeled, so an MMCR write that selects an event or enables the
    // performance-monitor interrupt stops emulation with the pc (and leaves the register as it
    // was). MMCR0 (750 manual): ENINT 0x04000000, PMC1INTCONTROL 0x8000, PMCINTCONTROL 0x4000,
    // PMC1SELECT 0x1FC0, PMC2SELECT 0x3F; MMCR1: PMC3SELECT 0xF8000000, PMC4SELECT 0x07C00000.
    const std::pair<int, std::uint32_t> counting[] = {
        {spr::kMmcr0, 0x00000080},     {spr::kMmcr0, 0x00000001}, {spr::kMmcr0, 0x04000000},
        {spr::kMmcr0, 0x00008000},     {spr::kMmcr0, 0x00004000}, {spr::kMmcr0 + 4, 0x08000000},
        {spr::kMmcr0 + 4, 0x00400000},
    };
    for (const auto& [number, value] : counting) {
        CAPTURE(number);
        CAPTURE(value);
        const std::uint32_t before = cpu.spr(number);
        cpu.set_gpr(3, value);
        f.load({mtspr(number, 3)});
        try {
            f.run(1);
            FAIL("expected GekkoError");
        } catch (const GekkoError& e) {
            CHECK(e.pc == GekkoFixture::kProgram);
            CHECK(e.word_or_address == value);
        }
        CHECK(cpu.spr(number) == before);
    }
    // Writing 0 (what the SDK does at boot) is accepted.
    cpu.set_spr(spr::kMmcr0, 0);
    cpu.set_spr(spr::kMmcr0 + 4, 0);
    CHECK(cpu.spr(spr::kMmcr0) == 0);
    cpu.set_spr(spr::kMmcr0 + 1, 5);  // PMC1, for the user-mode read below
    // The user-level copies are read-only.
    CHECK_THROWS_AS(cpu.set_spr(spr::kUmmcr0, 0), GekkoError);
    // The user-level copies are readable in user mode; the supervisor ones are not (bit 4 of
    // the SPR number: 952 = 0x3B8 has it, 936 = 0x3A8 does not).
    cpu.set_msr(kPr);
    f.load({mfspr(7, spr::kUmmcr0 + 1)});
    f.run(1);
    CHECK(cpu.gpr(7) == 5);
    f.load({mfspr(7, spr::kMmcr0)});
    f.run(1);
    CHECK(cpu.pc() == 0x700);  // program exception, privileged
    CHECK(cpu.spr(spr::kSrr1) == (kPr | Gekko::kProgramPrivileged));
}

TEST_CASE("Fastmem uses live big-endian data only within the mapped span and respects DBAT writes") {
    FlatBus bus;
    std::array<std::uint8_t, 16> direct{};
    Gekko cpu(bus);
    cpu.set_fastmem(direct);
    boot_bats(cpu);
    cpu.set_msr(kIr | kDr | Gekko::kMsrFp);
    cpu.set_pc(0x80003000u);
    cpu.set_gpr(4, 0x80000000u);
    cpu.set_gpr(3, 0xABCD1234);
    std::uint32_t at = 0x3000;
    for (auto word : {stw(3, 0, 4), lbz(5, 0, 4), lhz(6, 2, 4), stw(3, 5, 4),
                      lwz(7, 5, 4), stfd(1, 8, 4), lfd(2, 8, 4), lwz(8, 16, 4), stw(3, 0, 4)}) {
        bus.write32(at, word);
        at += 4;
    }
    cpu.set_ps(1, -2.0, 0.0);
    bus.write32(16, 0xA0B0C0D0);
    cpu.step();
    CHECK(direct[0] == 0xAB);
    CHECK(direct[3] == 0x34);
    CHECK(bus.read32(0) == 0);
    direct[0] = 0xFE;
    for (int i = 0; i < 7; ++i) cpu.step();
    CHECK(cpu.gpr(5) == 0xFE);
    CHECK(cpu.gpr(6) == 0x1234);
    CHECK(cpu.gpr(7) == 0xABCD1234);
    CHECK(cpu.ps0(2) == -2.0);
    CHECK(direct[8] == 0xC0);
    CHECK(cpu.gpr(8) == 0xA0B0C0D0);
    cpu.set_fastmem({});
    cpu.step();
    CHECK(bus.read32(0) == 0xABCD1234);
    CHECK(direct[0] == 0xFE);
    cpu.set_fastmem(direct);
    cpu.set_pc(0x80003020u);
    cpu.set_spr(spr::kDbat0l, 1); // now read-only
    cpu.step();
    CHECK(cpu.pc() == 0x300);
    CHECK(direct[0] == 0xFE);
}

TEST_CASE("direct instruction reads use live big-endian MEM1 after BAT translation") {
    ezy::gc::Memory memory;
    Gekko cpu(memory, memory.mem1());
    constexpr std::uint32_t end = ezy::gc::Memory::kMem1Size - 4;
    constexpr std::uint32_t pc = 0x80000000u | end;
    boot_bats(cpu);
    cpu.set_msr(kIr | kDr);
    memory.write32(end, li(3, 0x1234));
    cpu.set_pc(pc);
    cpu.step();
    CHECK(cpu.gpr(3) == 0x1234u);
    CHECK(cpu.pc() == pc + 4);

    memory.write32(end, li(3, 0x5678));
    cpu.set_pc(pc);
    cpu.step();
    CHECK(cpu.gpr(3) == 0x5678u);

    // The first word after RAM still goes through the bus with the executing PC attached.
    try {
        cpu.step();
        FAIL_CHECK("Expected an unmapped instruction read to throw");
    } catch (const ezy::gc::BusError& error) {
        CHECK(error.pc == pc + 4);
        CHECK(error.word_or_address == end + 4);
    }
}

TEST_CASE("direct instruction reads outside MEM1 fall back to the bus") {
    ezy::gc::Memory memory;
    Gekko cpu(memory, memory.mem1());
    cpu.set_msr(0);
    cpu.set_spr(spr::kHid2, Gekko::kHid2Lce);
    const auto address = ezy::gc::Memory::kLockedCacheBase;
    memory.write32(address, li(3, 0x2345));
    cpu.set_pc(address);
    cpu.step();
    CHECK(cpu.gpr(3) == 0x2345u);
}
