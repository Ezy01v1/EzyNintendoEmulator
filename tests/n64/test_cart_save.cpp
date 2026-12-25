#include <doctest/doctest.h>

#include <algorithm>
#include <cstdint>
#include <string_view>
#include <vector>

#include "n64/bus.hpp"
#include "n64/cart_save.hpp"
#include "n64/cartridge.hpp"
#include "n64/n64.hpp"
#include "n64/pif.hpp"
#include "n64/scheduler.hpp"

using namespace ezy::n64;

namespace {

std::vector<std::uint8_t> game(std::string_view id, char region = 'E', std::uint8_t revision = 0) {
    std::vector<std::uint8_t> rom(0x2000, 0);
    rom[0] = 0x80, rom[1] = 0x37, rom[2] = 0x12, rom[3] = 0x40;
    std::copy(id.begin(), id.end(), rom.begin() + 0x3B);
    rom[0x3E] = static_cast<std::uint8_t>(region), rom[0x3F] = revision;
    return rom;
}

SaveType type_of(std::string_view id, char region = 'E', std::uint8_t revision = 0) {
    return detect_save_type(*Cartridge::load(game(id, region, revision)));
}

struct Machine {
    explicit Machine(std::string_view id) : cart(*Cartridge::load(game(id))), bus(scheduler, cart) {}

    void dma(std::uint32_t dram, std::uint32_t cart_address, std::uint32_t bytes, bool to_rdram) {
        bus.write32(0x04600000, dram);
        bus.write32(0x04600004, cart_address);
        bus.write32(to_rdram ? 0x0460000C : 0x04600008, bytes - 1);
    }

    Scheduler scheduler;
    Cartridge cart;
    Bus bus;
};

// Channel 0, command 0x03 (write 32 bytes) or 0x02 (read them).
void pak_command(Pif& pif, std::uint8_t command, std::uint16_t address, std::uint8_t fill = 0) {
    auto ram = pif.ram();
    std::fill(ram.begin(), ram.end(), std::uint8_t{0xFE});
    const bool write = command == 0x03;
    ram[0] = write ? 35 : 3, ram[1] = write ? 1 : 33, ram[2] = command;
    ram[3] = static_cast<std::uint8_t>(address >> 8), ram[4] = static_cast<std::uint8_t>(address);
    if (write) std::fill_n(ram.begin() + 5, 32, fill);
    pif.run_commands();
}

}  // namespace

TEST_CASE("the game's ID says which save memory it has") {
    CHECK(type_of("NSM") == SaveType::Eeprom4k);   // Super Mario 64
    CHECK(type_of("NDO") == SaveType::Eeprom16k);  // Donkey Kong 64
    CHECK(type_of("CZL") == SaveType::Sram);       // Ocarina of Time
    CHECK(type_of("NMQ") == SaveType::Flash);      // Paper Mario
    CHECK(type_of("NK4", 'J', 0) == SaveType::Sram);
    CHECK(type_of("NK4", 'J', 2) == SaveType::Eeprom16k);
    CHECK(type_of("NED", 'E', 0x50) == SaveType::Flash);  // homebrew
    CHECK(type_of("XXX") == SaveType::Unknown);
}

TEST_CASE("SRAM keeps what the PI DMA writes") {
    Machine m("CZL");
    for (std::uint32_t i = 0; i < 64; ++i) m.bus.write8(0x1000 + i, static_cast<std::uint8_t>(i + 1));
    CHECK_FALSE(m.bus.save().dirty());
    m.dma(0x1000, 0x08000100, 64, false);
    CHECK(m.bus.save().dirty());
    CHECK(m.bus.save().data()[0x100] == 1);
    CHECK(m.bus.save().data()[0x13F] == 64);
    CHECK(m.bus.read32(0x08000100) == 0x01020304);
    m.dma(0x2000, 0x08000110, 16, true);
    CHECK(m.bus.read32(0x2000) == 0x11121314);
    // Past the 32 KiB there is nothing.
    m.dma(0x2000, 0x08008000, 16, true);
    CHECK(m.bus.read32(0x2000) == 0);
}

TEST_CASE("a cartridge without SRAM ignores the DMA") {
    Machine m("NSM");
    m.dma(0x1000, 0x08000000, 64, false);
    CHECK_FALSE(m.bus.save().dirty());
    CHECK(m.bus.save().data().empty());
}

// The commands libultra's osFlash functions send.
TEST_CASE("FlashRAM erases sectors and programs pages") {
    Machine m("NZS");
    constexpr std::uint32_t kCommand = 0x08010000;
    m.bus.write32(kCommand, 0xE1000000);
    m.dma(0x2000, 0x08000000, 8, true);
    CHECK(m.bus.read32(0x2000) == 0x11118001);
    CHECK(m.bus.read32(0x2004) == 0x00C2001E);

    for (std::uint32_t i = 0; i < 128; ++i) m.bus.write8(0x1000 + i, static_cast<std::uint8_t>(i));
    m.bus.write32(kCommand, 0xB4000000);
    m.dma(0x1000, 0x08000000, 128, false);
    m.bus.write32(kCommand, 0xA5000000 | 130);  // page 130, in the second sector
    CHECK((m.bus.read32(0x08000000) & 0xFF) == 0x04);
    m.bus.write32(kCommand, 0xD2000000);
    m.bus.write32(0x08000000, 0);  // clear the status
    CHECK((m.bus.read32(0x08000000) & 0xFF) == 0);
    CHECK(m.bus.save().dirty());

    // This chip's array is addressed in halfwords.
    m.bus.write32(kCommand, 0xF0000000);
    m.dma(0x2000, 0x08000000 + 130 * 64, 128, true);
    CHECK(m.bus.read32(0x2000) == 0x00010203);
    CHECK(m.bus.read32(0x207C) == 0x7C7D7E7F);

    m.bus.write32(kCommand, 0x4B000000 | 5);  // the first sector: page 130 stays
    m.bus.write32(kCommand, 0x78000000);
    CHECK((m.bus.read32(0x08000000) & 0xFF) == 0x08);
    CHECK(m.bus.save().data()[130 * 128 + 1] == 1);
    m.bus.write32(kCommand, 0x4B000000 | 200);
    m.bus.write32(kCommand, 0x78000000);
    CHECK(m.bus.save().data()[130 * 128 + 1] == 0xFF);
}

TEST_CASE("an unknown game gets the chip it writes to") {
    Machine sram("XXX");
    sram.dma(0x1000, 0x08000000, 64, false);
    CHECK(sram.bus.save().type() == SaveType::Sram);
    Machine flash("XXX");
    flash.bus.write32(0x08010000, 0xE1000000);
    CHECK(flash.bus.save().type() == SaveType::Flash);
}

TEST_CASE("the 16 Kbit EEPROM says so and has 256 blocks") {
    Machine m("NDO");
    Pif& pif = m.bus.pif();
    CHECK(pif.eeprom().size() == 2048);
    auto ram = pif.ram();
    const std::uint8_t status[] = {0, 0, 0, 0, 1, 3, 0, 0xFF, 0xFF, 0xFF, 0xFE};
    std::copy(std::begin(status), std::end(status), ram.begin());
    pif.run_commands();
    CHECK(ram[8] == 0xC0);
    const std::uint8_t write[] = {0, 0, 0, 0, 10, 1, 5, 200, 1, 2, 3, 4, 5, 6, 7, 8, 0xFF, 0xFE};
    std::copy(std::begin(write), std::end(write), ram.begin());
    pif.run_commands();
    CHECK(pif.eeprom()[200 * 8] == 1);
    CHECK(pif.eeprom()[(200 % 64) * 8] == 0xFF);
    CHECK_FALSE(pif.load_eeprom(std::vector<std::uint8_t>(512)));
}

TEST_CASE("the Controller Pak comes formatted and keeps what is written") {
    Pif pif;
    pak_command(pif, 0x02, 0x0020);  // the ID block and its two checksums
    const auto ram = pif.ram();
    CHECK((ram[1] & 0xC0) == 0);
    unsigned sum = 0;
    for (std::size_t i = 0; i < 0x1C; i += 2) sum += static_cast<unsigned>((ram[5 + i] << 8) | ram[6 + i]);
    CHECK(((ram[5 + 0x1C] << 8) | ram[5 + 0x1D]) == static_cast<int>(sum & 0xFFFF));
    CHECK(((ram[5 + 0x1E] << 8) | ram[5 + 0x1F]) == static_cast<int>((0xFFF2 - sum) & 0xFFFF));
    CHECK_FALSE(pif.pak_dirty());

    pak_command(pif, 0x03, 0x1000, 0xFF);
    CHECK(pif.pak_dirty());
    CHECK(pif.pak()[0x1000] == 0xFF);
    CHECK(pif.pak()[0x101F] == 0xFF);
    const std::uint8_t crc = ram[37];
    pak_command(pif, 0x02, 0x1000);
    CHECK(ram[5] == 0xFF);
    CHECK(ram[37] == crc);
    // No memory at the Rumble Pak's probe address.
    pak_command(pif, 0x03, 0x8000, 0x80);
    pak_command(pif, 0x02, 0x8000);
    CHECK(ram[5] == 0);
    CHECK(ram[37] == 0);  // the CRC of zeros
}

TEST_CASE("the Rumble Pak answers its probe and runs its motor") {
    Pif pif;
    const auto ram = pif.ram();
    CHECK_FALSE(pif.pak_has_notes());
    pif.set_rumble_pak(true);
    // libultra's osMotorInit: with 0xFE at the probe it does not answer, with 0x80 it does.
    pak_command(pif, 0x03, 0x8000, 0xFE);
    pak_command(pif, 0x02, 0x8000);
    CHECK(ram[5] == 0x00);
    pak_command(pif, 0x03, 0x8000, 0x80);
    pak_command(pif, 0x02, 0x8000);
    CHECK(ram[5] == 0x80);
    CHECK(ram[36] == 0x80);
    CHECK_FALSE(pif.motor());
    pak_command(pif, 0x03, 0xC000, 0x01);
    CHECK(pif.motor());
    pak_command(pif, 0x03, 0xC000, 0x00);
    CHECK_FALSE(pif.motor());
    // It has no memory, and the other pak's stays as it was.
    pak_command(pif, 0x03, 0x0300, 0x41);
    pak_command(pif, 0x02, 0x0300);
    CHECK(ram[5] == 0);
    CHECK_FALSE(pif.pak_dirty());
    pak_command(pif, 0x03, 0xC000, 0x01);
    pif.set_rumble_pak(false);
    CHECK_FALSE(pif.motor());
    pak_command(pif, 0x03, 0xC000, 0x01);
    CHECK_FALSE(pif.motor());
    pak_command(pif, 0x03, 0x0300, 0x41);
    CHECK(pif.pak_has_notes());
}

TEST_CASE("a save state keeps the save memories") {
    auto n64 = N64::create(game("CZL"));
    REQUIRE(n64);
    std::vector<std::uint8_t> sram(CartSave::kSramBytes, 7);
    REQUIRE(n64->bus().save().load(sram));
    const auto state = n64->save_state();
    sram.assign(sram.size(), 9);
    REQUIRE(n64->bus().save().load(sram));
    REQUIRE(n64->load_state(state));
    CHECK(n64->bus().save().data()[100] == 7);
}
