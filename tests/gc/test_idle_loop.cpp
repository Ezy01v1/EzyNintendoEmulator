#include <doctest/doctest.h>

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

#include "disc_builder.hpp"
#include "gc/gamecube.hpp"
#include "gc/gekko/gekko_jit.hpp"
#include "ppc_asm.hpp"

using namespace ezy::gc;
using namespace ppc;

namespace {

constexpr std::uint32_t kEntry = DiscBuilder::kDolOffset + 0x100;

// A program at the DOL's entry with a function 0x80 bytes after it, which the program calls.
TempImage program(const char* name, const std::vector<std::uint32_t>& main, const std::vector<std::uint32_t>& function) {
    DiscBuilder builder;
    builder.put32(DiscBuilder::kDolOffset + 0x90, 0xC0);  // text0, up to the data
    for (std::uint32_t i = 0; i < main.size(); ++i) builder.put32(kEntry + 4 * i, main[i]);
    for (std::uint32_t i = 0; i < function.size(); ++i) builder.put32(kEntry + 0x80 + 4 * i, function[i]);
    return builder.write(name);
}

struct Pair {
    std::unique_ptr<GameCube> plain, skipping;
    explicit Pair(const TempImage& image) : plain(GameCube::create(image)), skipping(GameCube::create(image)) {
        for (auto* gc : {plain.get(), skipping.get()}) {
            REQUIRE(gc != nullptr);
            REQUIRE(gc->set_cpu_jit(true));
            gc->cpu().state().dec = 0x7FFFFFFF;  // no interrupt to wait for
        }
        skipping->set_idle_skip(true);
    }
    void run(int fields) {
        for (int i = 0; i < fields; ++i) {
            plain->run_field();
            skipping->run_field();
            REQUIRE(plain->cycles() == skipping->cycles());
            const auto &a = plain->cpu().state(), &b = skipping->cpu().state();
            REQUIRE(a.pc == b.pc);
            REQUIRE(a.gpr == b.gpr);
            REQUIRE(a.cr == b.cr);
            REQUIRE(a.lr == b.lr);
            REQUIRE(a.tb == b.tb);
            REQUIRE(a.dec == b.dec);
        }
    }
};

// main: r1 = a stack, r13 = data; then a loop that calls the function until r3 is not 0.
std::vector<std::uint32_t> waiting_main() {
    return {lis(1, 0x8040), lis(13, 0x8030), li(5, 0), bl(0x80 - 12), cmplwi(0, 3, 0), bc(12, 2, -8), addi(5, 5, 1), b(-16)};
}

}  // namespace

TEST_CASE("a loop that waits through a function is skipped, and nothing else changes") {
    if (!GekkoJit::available()) return;
    // The function saves its return address, writes what is there already and gives a word of memory.
    Pair pair(program("idle_wait", waiting_main(),
                      {mfspr(0, spr::kLr), stw(0, 4, 1), stw(5, 0, 13), lwz(3, 8, 13), lwz(0, 4, 1), mtspr(spr::kLr, 0), bclr(20, 0, false)}));
    pair.run(12);
    CHECK(pair.plain->idle_instructions() == 0);
    CHECK(pair.skipping->idle_instructions() > pair.skipping->stats().instructions / 2);
    // Somebody ends the wait: both go on, and wait again.
    for (auto* gc : {pair.plain.get(), pair.skipping.get()}) gc->memory().write32(0x00300008, 1);
    pair.run(1);
    CHECK(pair.skipping->cpu().gpr(5) > 0);
    for (auto* gc : {pair.plain.get(), pair.skipping.get()}) gc->memory().write32(0x00300008, 0);
    pair.run(4);
}

TEST_CASE("a loop that counts, looks at the time or asks a device is not skipped") {
    if (!GekkoJit::available()) return;
    std::vector<std::uint32_t> function;
    SUBCASE("a counter in memory") { function = {lwz(4, 0, 13), addi(4, 4, 1), stw(4, 0, 13), lwz(3, 8, 13), bclr(20, 0, false)}; }
    SUBCASE("the time base") { function = {x_form(31, 6, 12, 8, 371), lwz(3, 8, 13), li(6, 0), bclr(20, 0, false)}; }
    SUBCASE("the VI's line") { function = {lis(7, 0xCC00), lhz(6, 0x202C, 7), li(6, 0), lwz(3, 8, 13), bclr(20, 0, false)}; }
    Pair pair(program("idle_not", waiting_main(), function));
    pair.run(8);
    CHECK(pair.skipping->idle_instructions() == 0);
}

TEST_CASE("the memory watch tells a value put back from one that changed") {
    std::array<std::uint8_t, 16> ram{1, 2, 3, 4};
    MemoryWatch watch;
    const auto write = [&](std::size_t at, std::vector<std::uint8_t> bytes) {
        watch.writing(ram.data() + at, static_cast<unsigned>(bytes.size()), bytes.data());
        std::copy(bytes.begin(), bytes.end(), ram.begin() + static_cast<std::ptrdiff_t>(at));
    };
    watch.begin();
    write(0, {1, 2});
    CHECK(watch.restored());
    write(1, {9, 9});
    CHECK_FALSE(watch.restored());
    write(1, {2, 3});
    CHECK(watch.restored());
    write(3, {5});
    CHECK_FALSE(watch.restored());
    watch.begin();
    CHECK(watch.restored());
    watch.device();
    CHECK(watch.devices());
}
