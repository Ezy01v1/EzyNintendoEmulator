#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace ezy::n64 {

class Cartridge;

// The memory a cartridge saves to. The first two sit on the joybus (Pif), the rest on the
// PI bus at 0x08000000 (CartSave).
enum class SaveType : std::uint8_t {
    Unknown,    // a game the table does not know: a 4 Kbit EEPROM, and SRAM or FlashRAM as soon as it writes one
    Eeprom4k,   // 512 bytes
    Eeprom16k,  // 2048 bytes
    Sram,       // 32 KiB, battery-backed
    Flash,      // 128 KiB
};

// Cartridges do not say which chip they carry: the game's ID (header 0x3B-0x3D) does.
[[nodiscard]] SaveType detect_save_type(const Cartridge& cart);
[[nodiscard]] std::string_view save_type_name(SaveType type);
// Whether the controller had better hold the Controller Pak than a Rumble Pak: the game may have
// nowhere else to save, or it has things to keep there and does not vibrate.
[[nodiscard]] bool wants_controller_pak(const Cartridge& cart);

// SRAM and FlashRAM, on PI domain 2 (n64brew "SRAM", "Flash RAM").
//
// SRAM is plain memory that the PI DMA reads and writes. FlashRAM (MX29L1100) is a command
// machine: the CPU writes a command to 0x08010000, DMA moves the data. It holds 1024 pages of
// 128 bytes in sectors of 128 pages, erased to 0xFF; programming a page can only clear bits.
// Everything completes at once.
class CartSave {
public:
    static constexpr std::uint32_t kBase = 0x08000000;
    static constexpr std::size_t kSramBytes = 32 * 1024, kFlashBytes = 128 * 1024;

    explicit CartSave(SaveType type = SaveType::Unknown);

    [[nodiscard]] SaveType type() const { return type_; }
    [[nodiscard]] static bool contains(std::uint32_t cart_address) {
        return cart_address >= kBase && cart_address < 0x10000000;
    }

    // CPU accesses (32 bits; `cart_address` is within contains()).
    [[nodiscard]] std::uint32_t read32(std::uint32_t cart_address) const;
    void write32(std::uint32_t cart_address, std::uint32_t value);
    // What the PI DMA moves, byte by byte: `offset` counts from the DMA's first cartridge address.
    [[nodiscard]] std::uint8_t dma_read(std::uint32_t cart_address, std::uint32_t offset) const;
    void dma_write(std::uint32_t cart_address, std::span<const std::uint8_t> bytes);

    // The bytes a .sra (32 KiB) or .fla (128 KiB) file holds; empty without such a chip.
    [[nodiscard]] std::span<const std::uint8_t> data() const { return data_; }
    // Replaces the contents; an unknown game takes the chip from the size. False (and nothing
    // changed) if the size is not the chip's.
    bool load(std::span<const std::uint8_t> data);
    [[nodiscard]] bool dirty() const { return dirty_; }
    void clear_dirty() { dirty_ = false; }

    template <class Ar>
    void serialize(Ar& ar) {
        ar(type_);
        if constexpr (Ar::kLoading) set_type(type_ <= SaveType::Flash ? type_ : SaveType::Unknown);
        ar(data_), ar(mode_), ar(status_), ar(erase_page_), ar(erase_chip_), ar(page_);
        if constexpr (Ar::kLoading) dirty_ = !data_.empty();  // the save memory changed: write it out
    }

private:
    enum class Mode : std::uint8_t { ReadArray, ReadId, Status, Erase, PageBuffer };

    void set_type(SaveType type);
    void command(std::uint32_t value);

    SaveType type_;
    std::vector<std::uint8_t> data_;
    Mode mode_ = Mode::ReadArray;
    std::uint8_t status_ = 0;
    std::uint16_t erase_page_ = 0;
    bool erase_chip_ = false;
    std::array<std::uint8_t, 128> page_{};
    bool dirty_ = false;  // host bookkeeping, not saved
};

}  // namespace ezy::n64
