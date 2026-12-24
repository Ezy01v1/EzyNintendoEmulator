#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <numeric>
#include <span>
#include <vector>

#include "disc_builder.hpp"
#include "gc/card_file.hpp"
#include "gc/disc.hpp"
#include "gc/exi.hpp"
#include "gc/memory.hpp"
#include "gc/memory_card.hpp"
#include "gc/pi.hpp"
#include "gc/scheduler.hpp"
#include "run_events.hpp"

using namespace ezy::gc;

namespace {
constexpr std::uint32_t kCsr = 0x00, kMar = 0x04, kLen = 0x08, kCr = 0x0C, kData = 0x10;
constexpr std::uint32_t kExiIntMask = 1u << 0, kExiInt = 1u << 1, kTcintMask = 1u << 2, kTcint = 1u << 3, kExt = 1u << 12;
constexpr std::uint32_t kMasks = kExiIntMask | kTcintMask, kSelected = 1u << 7;

int word(std::span<const std::uint8_t> bytes, std::size_t at) { return bytes[at] << 8 | bytes[at + 1]; }

// The SDK's CARD library, near enough: what it sends for each thing it does.
struct Slot {
    Pi pi;
    Scheduler scheduler;
    std::vector<std::uint8_t> ram = std::vector<std::uint8_t>(Memory::kMem1Size);
    Exi exi{scheduler, pi, ram};

    Slot() {
        exi.insert_card(MemoryCard::formatted(1000, false));
        pi.write32(0x04, 1u << Pi::kExi);
        exi.write32(kCsr, kMasks | 1u << 11);  // drops the EXTINT of the start
    }
    void select() { exi.write32(kCsr, kMasks | kSelected); }
    void deselect() { exi.write32(kCsr, kMasks | kTcint); }
    void send(std::initializer_list<std::uint8_t> bytes) {
        for (const auto byte : bytes) {
            exi.write32(kData, std::uint32_t{byte} << 24);
            exi.write32(kCr, 1 | 1u << 2);
        }
    }
    std::uint32_t receive(unsigned bytes) {
        exi.write32(kCr, 1 | (bytes - 1) << 4);
        return exi.read32(kData) >> (32 - 8 * bytes);
    }
    void address(std::uint8_t command, std::uint32_t at) {
        send({command, static_cast<std::uint8_t>(at >> 17), static_cast<std::uint8_t>(at >> 9),
              static_cast<std::uint8_t>(at >> 7 & 3), static_cast<std::uint8_t>(at & 0x7F)});
    }
    void dma(std::uint32_t at, std::uint32_t bytes, bool write) {
        exi.write32(kCsr, kMasks | kSelected | kTcint);
        exi.write32(kMar, at);
        exi.write32(kLen, bytes);
        exi.write32(kCr, 1 | 2 | (write ? 1u << 2 : 0u));
    }
    void wait(std::uint64_t cycles) {
        run_events_to(scheduler, scheduler.now() + cycles, [&](const Scheduler::Due& due) {
            if (due.type == EventType::CardDone) exi.on_card_done();
            else if (due.type == EventType::CardDma) exi.on_card_dma_done();
        });
    }
    std::uint32_t status() {
        select();
        send({0x83, 0});
        const auto value = receive(1);
        deselect();
        return value;
    }
};
}  // namespace

TEST_CASE("a new memory card is formatted as the console does it") {
    const auto image = MemoryCard::formatted(772'000'000, false);
    REQUIRE(image.size() == 0x200000);
    const auto block = [&](std::size_t i) { return std::span(image).subspan(i * MemoryCard::kBlockSize, MemoryCard::kBlockSize); };
    // What the SDK's CARDCheck looks at: the sums, the size, the slot, the encoding.
    const auto sums = [&](std::span<const std::uint8_t> b, std::size_t from, std::size_t to, std::size_t at) {
        int sum = 0, inverse = 0;
        for (std::size_t i = from; i < to; i += 2) {
            sum += word(b, i);
            inverse += word(b, i) ^ 0xFFFF;
        }
        CHECK(word(b, at) == (sum & 0xFFFF) % 0xFFFF);
        CHECK(word(b, at + 2) == (inverse & 0xFFFF) % 0xFFFF);
    };
    sums(block(0), 0, 0x1FC, 0x1FC);
    CHECK(word(block(0), 0x20) == 0);
    CHECK(word(block(0), 0x22) == 16);
    CHECK(word(block(0), 0x24) == 0);
    CHECK(word(MemoryCard::formatted(0, true), 0x24) == 1);
    for (const std::size_t copy : {1u, 2u}) {
        sums(block(copy), 0, 0x1FFC, 0x1FFC);
        CHECK(block(copy)[0] == 0xFF);
    }
    for (const std::size_t copy : {3u, 4u}) {
        sums(block(copy), 4, 0x2000, 0);
        CHECK(word(block(copy), 6) == 251);
        CHECK(word(block(copy), 8) == 4);
        CHECK(std::ranges::all_of(block(copy).subspan(10), [](auto byte) { return byte == 0; }));
    }
    CHECK(MemoryCard::valid_size(0x80000));
    CHECK(MemoryCard::valid_size(0x1000000));
    for (const std::size_t bytes : {0u, 0x40000u, 0x200001u, 0x300000u, 0x2000000u}) CHECK_FALSE(MemoryCard::valid_size(bytes));
}

TEST_CASE("a card in slot A is there, with its ID and size, and the console knows it") {
    Slot slot;
    CHECK((slot.exi.read32(kCsr) & kExt) != 0);
    CHECK((slot.exi.read32(0x14) & kExt) == 0);  // slot B is empty
    slot.select();
    slot.send({0, 0});  // EXIGetID
    CHECK(slot.receive(4) == 0x10);
    slot.deselect();
    CHECK(slot.status() == 0x41);  // unlocked and ready
    // The SRAM's flash ID and its checksum. The SDK checks the serial with them.
    const auto sram = slot.exi.sram();
    const auto id = slot.exi.card()->flash_id();
    CHECK(std::ranges::equal(sram.subspan(0x14, 12), id));
    CHECK(static_cast<std::uint8_t>(~std::accumulate(id.begin(), id.end(), 0)) == sram[0x3A]);
    CHECK(id[0] == 'E');
    std::uint64_t time = std::uint64_t{1000} * 40'500'000;
    for (std::size_t i = 0; i < 12; ++i) {
        time = (time * 1103515245 + 12345) >> 16;
        CHECK(slot.exi.card()->image()[i] == static_cast<std::uint8_t>(id[i] + time));
        time = (time * 1103515245 + 12345) >> 16 & 0x7FFF;
    }
}

TEST_CASE("a memory card erases, programs and reads back, with its interrupts and times") {
    Slot slot;
    const auto writes = slot.exi.card()->writes();
    slot.select();
    slot.send({0x81, 1});  // interrupts on
    slot.deselect();
    constexpr std::uint32_t at = 10 * 0x2000 + 0x400;
    slot.select();
    slot.send({0xF2, 0xFF});  // too short to do anything
    slot.deselect();
    CHECK(slot.exi.card()->writes() == writes);

    // Program 128 bytes of a page by DMA.
    for (std::uint32_t i = 0; i < 128; ++i) slot.ram[0x1000 + i] = static_cast<std::uint8_t>(i + 1);
    slot.select();
    slot.address(0xF2, at + 0x80);
    slot.dma(0x1000, 128, true);
    CHECK((slot.exi.read32(kCr) & 1) != 0);  // still going
    CHECK((slot.exi.read32(kCsr) & kTcint) == 0);
    slot.wait(100'000);
    CHECK((slot.exi.read32(kCr) & 1) != 0);
    slot.wait(600'000);
    CHECK((slot.exi.read32(kCr) & 1) == 0);
    CHECK((slot.exi.read32(kCsr) & kTcint) != 0);
    slot.deselect();
    CHECK(slot.status() == 0xC0);  // busy
    CHECK_FALSE(slot.pi.line());
    slot.wait(MemoryCard::kCommandCycles);
    CHECK((slot.exi.read32(kCsr) & kExiInt) != 0);
    CHECK(slot.pi.line());
    slot.exi.write32(kCsr, kMasks | kExiInt);
    CHECK_FALSE(slot.pi.line());
    CHECK(slot.status() == 0x41);
    CHECK(slot.exi.card()->writes() == writes + 1);
    CHECK(slot.exi.card()->image()[at + 0x80] == 1);
    CHECK(slot.exi.card()->image()[at + 0xFF] == 128);
    CHECK(slot.exi.card()->image()[at + 0x100] == 0xFF);

    // Read the page from its middle: it goes round.
    slot.select();
    slot.address(0x52, at + 0x100);
    slot.send({0, 0, 0, 0});
    slot.dma(0x2000, 512, false);
    slot.wait(500'000);
    CHECK((slot.exi.read32(kCsr) & kTcint) != 0);
    CHECK(slot.ram[0x2000] == 0xFF);
    CHECK(slot.ram[0x2000 + 0x180] == 1);
    CHECK(slot.ram[0x2000 + 0x1FF] == 128);
    slot.deselect();

    // Erase the block; the one after it stays.
    slot.select();
    slot.send({0xF1, static_cast<std::uint8_t>(at >> 17), static_cast<std::uint8_t>(at >> 9)});
    slot.deselect();
    slot.wait(MemoryCard::kCommandCycles);
    CHECK(slot.exi.card()->image()[at + 0x80] == 0xFF);
    CHECK(slot.exi.card()->image()[0x22 + 1] == 16);
    slot.select();
    slot.send({0xF4, 0, 0});
    slot.deselect();
    CHECK(std::ranges::all_of(slot.exi.card()->image(), [](auto byte) { return byte == 0xFF; }));
}

TEST_CASE("the card's file is written once the game stops, whole, and keeps the last one") {
    namespace fs = std::filesystem;
    DiscBuilder builder;
    const auto image = builder.write("gc_card_file");
    const auto disc = Disc::open(image);
    REQUIRE(disc);
    const fs::path path = fs::temp_directory_path() / "ezy_card_test.card.raw";
    const auto beside = [&](const char* suffix) { return fs::path(path) += suffix; };
    const auto clean = [&] { for (const char* s : {"", ".bak", ".tmp"}) fs::remove(beside(s)); };
    const auto bytes = [](const fs::path& p) {
        std::ifstream file(p, std::ios::binary);
        return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(file), {});
    };
    const auto program = [](MemoryCard& card, std::uint8_t value) {
        card.select();
        for (const std::uint8_t byte : {0xF2, 0, 0x50, 0, 0}) (void)card.exchange(byte);
        (void)card.exchange(value);
        CHECK(card.deselect());
        CHECK_FALSE(card.finish());
    };
    clean();
    CHECK(CardFile::beside("a/Game (USA).nkit.iso").filename() == "Game (USA).nkit.card.raw");
    {
        CardFile file(path);
        MemoryCard card(*file.load(*disc));
        for (int i = 0; i < 100; ++i) file.update(card);
        file.update(card, true);
        CHECK_FALSE(fs::exists(path));  // the game never wrote
        program(card, 1);
        for (int i = 0; i < 40; ++i) file.update(card);
        program(card, 2);
        for (int i = 0; i < 40; ++i) file.update(card);
        CHECK_FALSE(fs::exists(path));
        for (int i = 0; i < 40; ++i) file.update(card);
        CHECK(std::ranges::equal(bytes(path), card.image()));
        CHECK_FALSE(fs::exists(beside(".bak")));
        program(card, 3);
        file.update(card, true);
        CHECK(bytes(path)[0xA000] == 3);
        CHECK_FALSE(fs::exists(beside(".bak")));  // this session's own
    }
    {
        CardFile file(path);
        MemoryCard card(*file.load(*disc));
        CHECK(card.image()[0xA000] == 3);
        program(card, 4);
        file.update(card, true);
        CHECK(bytes(path)[0xA000] == 4);
        CHECK(bytes(beside(".bak"))[0xA000] == 3);
        CHECK_FALSE(fs::exists(beside(".tmp")));
    }
    std::ofstream(path, std::ios::binary | std::ios::trunc) << "not a card";
    CHECK_FALSE(CardFile(path).load(*disc));
    CHECK(bytes(path).size() == 10);
    clean();
}
