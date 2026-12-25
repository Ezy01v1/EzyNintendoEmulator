#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

#include "common/state.hpp"
#include "mips_asm.hpp"
#include "n64/bus.hpp"
#include "n64/cartridge.hpp"
#include "n64/rsp_regs.hpp"
#include "n64_test_helpers.hpp"

namespace {

using namespace ezy::n64;

// One RSP with its own scheduler, MI, RDP and RDRAM, driven either one instruction per
// scheduler event (step, the reference) or by run(), which may skip DMA wait loops.
struct World {
    RspRegs rsp{RspMode::Interpreter};
    Scheduler scheduler;
    Mi mi;
    Rdp rdp;
    std::vector<std::uint8_t> rdram = std::vector<std::uint8_t>(0x10000);

    void load(const std::vector<std::uint32_t>& words) {
        for (std::size_t i = 0; i < rdram.size(); ++i) rdram[i] = static_cast<std::uint8_t>(i * 7 + 3);
        std::vector<std::uint8_t> bytes;
        for (const auto word : words)
            for (unsigned i = 0; i < 4; ++i) bytes.push_back(static_cast<std::uint8_t>(word >> (24 - 8 * i)));
        rsp.write_memory(0x1000, bytes);
        rsp.write_sp(0x10, 0x101, mi, scheduler, 0);  // clear halt, interrupt on break
    }

    void advance(std::uint64_t bound, std::uint64_t vi_period, bool use_run) {
        scheduler.advance_to(bound);
        while (const auto due = scheduler.pop_due()) {
            switch (due->type) {
                case EventType::RspStep:
                    if (use_run) rsp.run(mi, rdp, scheduler, due->when, false);
                    else rsp.step(mi, rdp, scheduler, due->when);
                    break;
                case EventType::SpDma: rsp.finish_dma_row(scheduler, rdram, due->when); break;
                case EventType::RdpWord:
                    rdp.step(mi, scheduler, rdram, rsp.dmem(), due->when);
                    break;
                case EventType::ViLine: scheduler.schedule(EventType::ViLine, due->when + vi_period); break;
                default: break;
            }
        }
    }

    std::vector<std::uint8_t> state() {
        ezy::StateWriter writer;
        rsp.serialize(writer, 12, rdp);
        mi.serialize(writer);
        return writer.take();
    }
};

// Two chained SP DMA reads of two 256-byte rows each, a wait on SP_DMA_FULL and then one
// on SP_DMA_BUSY (with the BNE operands the other way round), then BREAK.
std::vector<std::uint32_t> program(unsigned prelude) {
    std::vector<std::uint32_t> words(prelude, mips::nop());
    const std::vector<std::uint32_t> body{
        mips::addiu(1, 0, (1 << 12) | 0xF8),
        mips::mtc0(0, 0), mips::mtc0(0, 1),
        mips::mtc0(1, 2),  // starts the first DMA
        mips::mtc0(1, 2),  // queues the second one
        mips::mfc0(2, 5), mips::bne(2, 0, -2), mips::nop(),
        mips::mfc0(3, 6), mips::bne(0, 3, -2), mips::nop(),
        mips::addiu(4, 0, 1),
        mips::r(0, 0, 0, 0, 0, 13),  // BREAK
    };
    words.insert(words.end(), body.begin(), body.end());
    return words;
}

}  // namespace

TEST_CASE("RSP run skips DMA wait loops with the same state and timing as stepping") {
    for (unsigned prelude : {0U, 1U, 2U}) {
        for (std::uint64_t bound_step : {1ULL, 5ULL, 7ULL, 64ULL, 1000ULL}) {
            for (std::uint64_t vi_period : {13ULL, 37ULL, 100000ULL}) {
                CAPTURE(prelude);
                CAPTURE(bound_step);
                CAPTURE(vi_period);
                World reference, skipping;
                reference.load(program(prelude));
                skipping.load(program(prelude));
                reference.scheduler.schedule(EventType::ViLine, vi_period);
                skipping.scheduler.schedule(EventType::ViLine, vi_period);
                for (std::uint64_t bound = 0; bound < 3000; bound += bound_step) {
                    reference.advance(bound, vi_period, false);
                    skipping.advance(bound, vi_period, true);
                    if (reference.state() != skipping.state() ||
                        reference.scheduler.next_event_time() != skipping.scheduler.next_event_time()) {
                        CAPTURE(bound);
                        FAIL("RSP state diverged");
                    }
                }
                CHECK(reference.rsp.halted());
                CHECK(reference.rsp.skipped_dma_wait_iterations() == 0);
                if (bound_step >= 64 && vi_period >= 37) CHECK(skipping.rsp.skipped_dma_wait_iterations() > 0);
            }
        }
    }
}

// Donkey Kong 64 waits for room in the RDP's list: MFC0 of DPC_CURRENT, then a few instructions.
TEST_CASE("RSP run skips any wait that repeats itself, with the same state and timing as stepping") {
    // The RDP reads 0x200 bytes of zeros (no operation) from RDRAM 0x1000 on.
    const std::vector<std::uint32_t> start{
        mips::addiu(1, 0, 0x1000), mips::addiu(2, 0, 0x1200), mips::addiu(5, 0, 0x1180),
        mips::mtc0(1, 8), mips::mtc0(2, 9),
    };
    const std::vector<std::uint32_t> tail{mips::mfc0(6, 11), mips::addiu(4, 0, 1), mips::r(0, 0, 0, 0, 0, 13)};
    const std::vector<std::vector<std::uint32_t>> loops{
        // An odd number of steps, so the two rhythms of the steps alternate.
        {mips::mfc0(3, 10), mips::special(3, 5, 7, 0, 0x2B), mips::addiu(8, 7, 3), mips::bne(7, 0, -4), mips::nop()},
        // Two reads, one in the delay slot of the branch.
        {mips::mfc0(3, 10), mips::special(3, 5, 7, 0, 0x2B), mips::bne(7, 0, -3), mips::mfc0(9, 11)},
        // It counts its rounds, so none may be skipped.
        {mips::mfc0(3, 10), mips::special(3, 5, 7, 0, 0x2B), mips::addiu(8, 8, 1), mips::bne(7, 0, -4), mips::nop()},
        // It counts them in memory.
        {mips::mfc0(3, 10), mips::lw(8, 0, 0x40), mips::addiu(8, 8, 1), mips::sw(8, 0, 0x40),
         mips::special(3, 5, 7, 0, 0x2B), mips::addiu(8, 0, 0), mips::bne(7, 0, -7), mips::nop()},
    };
    for (std::size_t which = 0; which < loops.size(); ++which) {
        for (const RspMode mode : {RspMode::Interpreter, RspMode::Jit}) {
            for (std::uint64_t bound_step : {1ULL, 7ULL, 64ULL, 1000ULL}) {
                for (std::uint64_t vi_period : {13ULL, 41ULL, 100000ULL}) {
                    CAPTURE(which);
                    CAPTURE(bound_step);
                    CAPTURE(vi_period);
                    auto words = start;
                    words.insert(words.end(), loops[which].begin(), loops[which].end());
                    words.insert(words.end(), tail.begin(), tail.end());
                    World reference, skipping{RspRegs{mode}};
                    for (World* world : {&reference, &skipping}) {
                        world->rdp.set_burst(32);
                        world->load(words);
                        std::fill(world->rdram.begin() + 0x1000, world->rdram.begin() + 0x1200, std::uint8_t{0});
                        world->scheduler.schedule(EventType::ViLine, vi_period);
                    }
                    for (std::uint64_t bound = 0; bound < 3000; bound += bound_step) {
                        reference.advance(bound, vi_period, false);
                        skipping.advance(bound, vi_period, true);
                        if (reference.state() != skipping.state() ||
                            reference.scheduler.next_event_time() != skipping.scheduler.next_event_time()) {
                            CAPTURE(bound);
                            FAIL("RSP state diverged");
                        }
                    }
                    CHECK(reference.rsp.halted());
                    if (which >= 2) CHECK(skipping.rsp.skipped_wait_rounds() == 0);
                    else if (bound_step >= 64 && vi_period > 41) CHECK(skipping.rsp.skipped_wait_rounds() > 0);
                }
            }
        }
    }
}

// Donkey Kong 64 and Ocarina of Time did not start: the CIC 6105's IPL3 waits on the RSP for the
// CPU to clear the semaphore, two million reads at most, while the CPU loads 1 MB of the game.
TEST_CASE("a semaphore read takes the RSP long enough for the CIC 6105's boot code") {
    const std::vector<std::uint32_t> words{
        mips::mfc0(3, 7),  // the first read takes it
        mips::mfc0(1, 7), mips::addiu(2, 2, 1), mips::sw(2, 0, 0), mips::bne(1, 0, -4), mips::nop(),  // SW of the count
    };
    for (const bool use_run : {false, true}) {
        CAPTURE(use_run);
        World world;
        world.load(words);
        constexpr std::uint64_t kCycles = 12'000;
        for (std::uint64_t at = 100; at <= kCycles; at += 100) world.advance(at, 0, use_run);
        const auto reads = static_cast<std::uint64_t>((world.rsp.read_memory8(2) << 8) | world.rsp.read_memory8(3));
        CHECK(reads > 500);
        // 2M reads must outlast the 18.7M CPU cycles of the transfer: more than 9 cycles each.
        CHECK(kCycles / reads > 9);
    }
}

// Ocarina of Time froze soon after a new file was opened. While the CPU loads the first 1 MB, the
// CIC 6105's IPL3 counts semaphore reads down from 0x200000 on the RSP; the game's RSP boot code
// checks that 0x4C000 to 0x4FFFF are left and, if not, writes over random code from then on.
TEST_CASE("the count that Ocarina of Time checks is the one of a console") {
    // One turn of that loop: MFC0, ADDI, BNE and its delay slot.
    World world;
    world.load({mips::mfc0(3, 7), mips::mfc0(1, 7), mips::addiu(2, 2, 1), mips::bne(1, 0, -3), mips::sw(2, 0, 0)});
    constexpr std::uint64_t kCycles = 100'000;
    for (std::uint64_t at = 100; at <= kCycles; at += 100) world.advance(at, 0, true);
    const auto turns = static_cast<std::uint64_t>((world.rsp.read_memory8(2) << 8) | world.rsp.read_memory8(3));
    const double cycles = static_cast<double>(kCycles) / static_cast<double>(turns);
    CHECK(cycles == doctest::Approx(10.5).epsilon(0.001));

    // The transfer, with the timing that a cartridge's header asks for (80 37 12 40).
    const auto cart = Cartridge::load(n64_test::counting_rom("PI TIMING"));
    REQUIRE(cart);
    Scheduler scheduler;
    Bus bus(scheduler, *cart);
    bus.write32(0x04600014, 0x40);
    bus.write32(0x04600018, 0x12);
    bus.write32(0x0460001C, 0x07);
    bus.write32(0x04600020, 0x03);
    bus.write32(0x04600000, 0x1000);
    bus.write32(0x04600004, 0x10001000);
    bus.write32(0x0460000C, 0xFFFFF);
    const std::uint64_t transfer = scheduler.earliest_except(~Scheduler::bit(EventType::PiDma));
    CHECK(transfer == 18'674'688);
    const double left = 0x200000 - static_cast<double>(transfer) / cycles;
    CHECK(left > 0x4C000);
    CHECK(left < 0x50000);
}
