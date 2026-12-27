#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <vector>

namespace ezy::gc::wii {

// What the player does with a Wii Remote and what is plugged into it.
struct WiimoteState {
    static constexpr std::uint16_t kLeft = 0x0001, kRight = 0x0002, kDown = 0x0004, kUp = 0x0008, kPlus = 0x0010, kTwo = 0x0100,
                                   kOne = 0x0200, kB = 0x0400, kA = 0x0800, kMinus = 0x1000, kHome = 0x8000;
    static constexpr std::uint8_t kZ = 1, kC = 2;

    std::uint16_t buttons = 0;
    // In units of gravity: +x to its left, +y to its back, +z up out of its buttons. At rest on a table z is 1.
    std::array<float, 3> acceleration{0, 0, 1};
    // Where it points on the screen: 0, 0 is the top left corner and 1, 1 the bottom right one.
    bool pointing = false;
    float point_x = 0.5F, point_y = 0.5F;

    bool nunchuk = false;
    std::uint8_t nunchuk_buttons = 0;
    float stick_x = 0, stick_y = 0;  // -1 to 1, up and right
    std::array<float, 3> nunchuk_acceleration{0, 0, 1};

    friend bool operator==(const WiimoteState&, const WiimoteState&) = default;
};

// A Wii Remote on the other side of its radio: the reports it takes and those it sends (WiiBrew,
// "Wiimote" and its pages about the extensions, read on 2026-12-26). A report is its number and its
// bytes. The speaker is silent.
class Wiimote {
public:
    Wiimote();
    void set_state(const WiimoteState& state) { state_ = state; }
    [[nodiscard]] bool rumble() const { return rumble_; }
    // As when it has just connected.
    void reset();
    void receive(std::span<const std::uint8_t> report);
    // What it sends now, every 5 ms: an answer, or what the player does.
    [[nodiscard]] std::optional<std::vector<std::uint8_t>> next();

private:
    void status();
    void acknowledge(std::uint8_t report, std::uint8_t error);
    void read_memory(std::span<const std::uint8_t> what);
    void write_memory(std::span<const std::uint8_t> what);
    [[nodiscard]] std::uint8_t* memory(bool registers, std::uint32_t address, std::uint32_t size);
    void put_buttons(std::vector<std::uint8_t>& out) const;
    void put_acceleration(std::vector<std::uint8_t>& out) const;
    void put_infrared(std::vector<std::uint8_t>& out, unsigned bytes) const;
    void put_extension(std::vector<std::uint8_t>& out, unsigned bytes) const;
    // What the extension gives of its bytes from `address` on, once the game has set a key.
    void encrypt(std::span<std::uint8_t> bytes, std::uint32_t address) const;
    void set_key();

    WiimoteState state_, sent_;
    std::deque<std::vector<std::uint8_t>> answers_;
    std::vector<std::uint8_t> eeprom_;
    std::array<std::uint8_t, 256> extension_{}, speaker_{}, camera_{};
    std::uint8_t leds_ = 0, mode_ = 0x30;
    bool rumble_ = false, continuous_ = false, infrared_ = false, speaker_on_ = false;
    // Of the extension's data, by the low three bits of its address: subtracted, then exclusive or.
    struct Key {
        std::array<std::uint8_t, 8> subtract{}, mix{};
    };
    std::optional<Key> key_;
    bool nunchuk_ = false;  // the one the game knows of
};

}  // namespace ezy::gc::wii
