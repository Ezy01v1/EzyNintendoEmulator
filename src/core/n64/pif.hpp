#pragma once

#include <array>
#include <cstdint>
#include <span>

namespace ezy::n64 {

// The PIF: 64 bytes of RAM shared with the CPU (through SI) and the joybus controller
// ports (n64brew "PIF", "Joybus Protocol").
//
// A joybus command block in PIF RAM is a list of per-channel entries, starting at port 0:
//   0x00         skip this channel        0xFF  padding         0xFE  end of the list
//   tx rx data   send tx bytes, receive rx bytes into the bytes that follow
// The last byte of RAM (63) is the control byte: bit 0 runs the joybus commands,
// bit 3 is the IPL3's "boot done" acknowledge. A command block stays armed after it
// runs: every later SI read of PIF RAM runs it again, which is how libultra polls the
// controllers (osContStartReadData writes the block only when the command changes).
//
// The controller holds a Controller Pak (32 KiB, 0x0000-0x7FFF): read 32 bytes 0x02, write
// 0x03. A new one comes formatted, as games expect. Or a Rumble Pak: no memory, 0x80 to a
// probe at 0x8000 that wrote 0x80, and a motor that 1 and 0 at 0xC000 switch on and off.
//
// Channel 4 is the cartridge's EEPROM, 4 Kbit (64 blocks of 8 bytes) or 16 Kbit (256): status
// 0x00, read block 0x04, write block 0x05. Games that save to it (Mario Kart 64) also wait for it
// at boot before they poll the controllers.
class Pif {
public:
    [[nodiscard]] std::span<std::uint8_t, 64> ram() { return ram_; }
    [[nodiscard]] std::span<const std::uint8_t, 64> ram() const { return ram_; }

    void run_commands();
    // Handles the control byte after the CPU (or an SI DMA) wrote PIF RAM.
    void after_write();
    // Called before an SI DMA copies PIF RAM to RDRAM.
    void before_read() { if (joybus_armed_) run_commands(); }
    // Port 0..3: A B Z Start Up Down Left Right, -, -, L R, C-Up C-Down C-Left C-Right.
    void set_buttons(int port, std::uint16_t buttons, std::int8_t x, std::int8_t y);
    static constexpr std::size_t kSmallEeprom = 512, kLargeEeprom = 2048, kPakBytes = 32 * 1024;
    // The cartridge has the 16 Kbit EEPROM (the games that do say so by their ID).
    void set_large_eeprom() { eeprom_bytes_ = kLargeEeprom; }
    // The EEPROM, as a .eep file holds it (512 or 2048 bytes in bus order).
    [[nodiscard]] std::span<const std::uint8_t> eeprom() const { return std::span(eeprom_).first(eeprom_bytes_); }
    // Replaces the contents; false (and nothing changed) unless data has the EEPROM's size.
    bool load_eeprom(std::span<const std::uint8_t> data);
    // Set by every block write the game makes, so the frontend knows to write the file.
    [[nodiscard]] bool eeprom_dirty() const { return eeprom_dirty_; }
    void clear_eeprom_dirty() { eeprom_dirty_ = false; }
    // The Controller Pak in port 0, as a .mpk file holds it (32 KiB); the same rules.
    [[nodiscard]] std::span<const std::uint8_t> pak() const { return pak_; }
    bool load_pak(std::span<const std::uint8_t> data);
    [[nodiscard]] bool pak_dirty() const { return pak_dirty_; }
    void clear_pak_dirty() { pak_dirty_ = false; }
    // Whether some game has saved something to it.
    [[nodiscard]] bool pak_has_notes() const;
    // Which of the two is in the controller; the Controller Pak keeps its contents meanwhile. Not
    // part of a save state: it is the player's choice.
    void set_rumble_pak(bool in) { rumble_pak_ = in, rumble_ready_ = motor_ = false; }
    [[nodiscard]] bool rumble_pak() const { return rumble_pak_; }
    [[nodiscard]] bool motor() const { return motor_; }

    template <class Ar>
    void serialize(Ar& ar, std::uint32_t version) {
        ar(ram_), ar(buttons_), ar(stick_);
        if (version >= 12) ar(joybus_armed_);
        else if constexpr (Ar::kLoading) joybus_armed_ = false;
        if (version >= 14) {
            ar(eeprom_), ar(pak_);
        } else if (version == 13) {
            for (std::size_t i = 0; i < kSmallEeprom; ++i) ar(eeprom_[i]);
        }
        // The save memories may have changed: write them out.
        if constexpr (Ar::kLoading) eeprom_dirty_ = version >= 13, pak_dirty_ = version >= 14;
    }

private:
    [[nodiscard]] static std::array<std::uint8_t, kPakBytes> formatted_pak();
    void run_eeprom(std::uint8_t cmd, std::size_t data, std::size_t tx_len, std::size_t resp, std::size_t rx_len,
                    std::uint8_t& rx_byte);
    void run_pak(std::uint8_t cmd, std::size_t data, std::size_t resp);
    void answer_cic_challenge();

    std::array<std::uint8_t, 64> ram_{};
    std::array<std::uint16_t, 4> buttons_{};
    std::array<std::int8_t, 8> stick_{};  // x, y per port
    bool joybus_armed_ = false;            // RAM holds a command block that SI reads rerun
    std::size_t eeprom_bytes_ = kSmallEeprom;
    std::array<std::uint8_t, kLargeEeprom> eeprom_ = [] {  // blank parts read back 0xFF
        std::array<std::uint8_t, kLargeEeprom> blank{};
        blank.fill(0xFF);
        return blank;
    }();
    std::array<std::uint8_t, kPakBytes> pak_ = formatted_pak();
    bool eeprom_dirty_ = false, pak_dirty_ = false;  // host bookkeeping, not saved
    bool rumble_pak_ = false, rumble_ready_ = false, motor_ = false;
};

}  // namespace ezy::n64
