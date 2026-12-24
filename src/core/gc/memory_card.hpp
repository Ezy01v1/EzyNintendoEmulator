#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace ezy::gc {

// A memory card: flash memory behind a serial interface, which moves a byte each way at a time.
// The commands and the format are those Dolphin documents (Core/HW/EXI/EXI_DeviceMemoryCard.cpp,
// Core/HW/GCMemcard/GCMemcard.*, Core/HW/Sram.cpp; master, read on 2026-12-24), and the image is
// the file it calls "raw".
//
// Selecting the card starts a command, whose first byte says which:
//   00  the ID: a dummy byte, then the size in megabits, 32 bits, again and again.
//   52  read: the address in 4 bytes, 4 dummy bytes, then data that goes round a 512-byte page.
//   81  the next byte turns the interrupt on (nonzero) or off.
//   83  the status, again and again.   85  the maker's ID.   89  clears the errors.
//   F1  erase a block of 8 KiB: 2 bytes of address.   F4  erase it all.
//   F2  program: the address in 4 bytes, then up to 128 bytes, which go round a page.
// The last three start when the card is deselected, and raise its interrupt when they are done.
class MemoryCard {
public:
    static constexpr std::size_t kBlockSize = 0x2000, kMegabit = 0x20000;
    // The 251-block card. Some games do not take the larger ones.
    static constexpr std::uint32_t kMegabits = 16;
    static constexpr std::uint64_t kCommandCycles = 5000;  // what an erase or a program takes

    // From 4 to 128 megabits, a power of two.
    [[nodiscard]] static bool valid_size(std::size_t bytes);
    // The image of a new card, formatted as the console does it: a header block, two copies of
    // the directory and two of the allocation table. `japanese`: file names in Shift JIS.
    [[nodiscard]] static std::vector<std::uint8_t> formatted(std::uint32_t seconds_since_2000, bool japanese,
                                                             std::uint32_t megabits = kMegabits);

    // `image` must have a valid size.
    explicit MemoryCard(std::vector<std::uint8_t> image);

    [[nodiscard]] std::span<const std::uint8_t> image() const { return image_; }
    // Grows when the image changes.
    [[nodiscard]] std::uint64_t writes() const { return writes_; }
    // What the console's SRAM has to hold for a card it knows: games refuse one formatted by
    // another console until it is unlocked.
    [[nodiscard]] std::array<std::uint8_t, 12> flash_id() const;

    void select() { position_ = 0; }
    // True if this starts a command that takes kCommandCycles: finish() then.
    bool deselect();
    [[nodiscard]] std::uint8_t exchange(std::uint8_t in);
    // The command is done. True if the card raises its interrupt.
    bool finish();

private:
    static constexpr std::uint8_t kBusy = 0x80, kUnlocked = 0x40, kEraseError = 0x10, kProgramError = 0x08, kReady = 0x01;
    static constexpr std::size_t kPage = 512, kProgramBytes = 128;

    void take_address(std::uint8_t byte);
    void next_in_page() { address_ = (address_ & ~(kPage - 1)) | ((address_ + 1) & (kPage - 1)); }
    [[nodiscard]] std::uint8_t& at_address() { return image_[address_ & (image_.size() - 1)]; }

    std::vector<std::uint8_t> image_;
    std::uint64_t writes_ = 0;
    std::uint8_t command_ = 0, status_ = kUnlocked | kReady;
    bool interrupts_ = false;
    std::size_t position_ = 0;  // bytes since the card was selected
    std::size_t address_ = 0;
    std::array<std::uint8_t, kProgramBytes> program_{};
};

}  // namespace ezy::gc
