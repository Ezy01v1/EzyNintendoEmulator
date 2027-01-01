#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <span>

namespace ezy::frontend {

// What a phone held as a Wii Remote does, from tools/phone_remote: `buttons` and `acceleration` as in
// gc::wii::WiimoteState.
struct PhoneState {
    std::uint32_t number = 0;  // of the message
    std::uint16_t buttons = 0;
    std::array<float, 3> acceleration{0, 0, 1};
    friend bool operator==(const PhoneState&, const PhoneState&) = default;
};

// A message is "EZP1", its number, the buttons, two bytes of nothing and three floats, little-endian.
inline constexpr std::size_t kPhoneMessage = 24;
// nullopt if it is not one. Unknown buttons are left out and the acceleration stays within what a
// remote measures.
[[nodiscard]] std::optional<PhoneState> parse_phone_message(std::span<const std::uint8_t> bytes);

// Listens to tools/phone_remote on this computer only (UDP on 127.0.0.1), and answers each look with
// "EZR1", the number of the last message and whether the remote shakes.
class PhoneRemote {
public:
    static constexpr std::uint16_t kPort = 26761;
    static constexpr std::chrono::milliseconds kSilence{500};  // after it the phone is gone

    // Port 0: any that is free.
    explicit PhoneRemote(std::uint16_t port = kPort);
    ~PhoneRemote();
    PhoneRemote(const PhoneRemote&) = delete;
    PhoneRemote& operator=(const PhoneRemote&) = delete;

    [[nodiscard]] std::uint16_t port() const { return port_; }  // 0: it could not listen
    // The last the phone said, or nullopt if there is none.
    [[nodiscard]] std::optional<PhoneState> poll(bool rumble, std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());

private:
    std::uintptr_t socket_;
    std::uint16_t port_ = 0;
    bool started_ = false;  // Winsock
    std::optional<PhoneState> last_;
    std::chrono::steady_clock::time_point heard_{};
};

}  // namespace ezy::frontend
