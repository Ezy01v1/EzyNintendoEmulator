#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <span>
#include <vector>

#include "gc/wii/ios.hpp"
#include "gc/wii/wiimote.hpp"

namespace ezy::gc::wii {

// The console's Bluetooth module, /dev/usb/oh1/57e/305. The game brings the whole protocol stack and
// talks to the module as over USB: commands (HCI), the events that answer them, and data packets
// (ACL) that carry L2CAP channels, over which the Wii Remotes send their reports (the Bluetooth 1.1
// specification; Dolphin's Core/IOS/USB/Bluetooth, read on 2026-12-26). Little-endian, except in the
// vectors of the requests.
//
// The remotes are paired already (SYSCONF's BT.DINF) and call the console as soon as it listens.
class Bluetooth final : public Device {
public:
    static constexpr std::size_t kRemotes = 4;

    explicit Bluetooth(Ios& ios) : ios_(ios) {}
    // The value of BT.DINF.
    [[nodiscard]] static std::vector<std::uint8_t> paired_devices();

    // A remote that is switched on, with what its player does. Only the first one is, at the start.
    void set_remote(std::size_t which, const WiimoteState& state) {
        remotes_[which].on = true;
        remotes_[which].wiimote.set_state(state);
    }
    [[nodiscard]] bool rumble(std::size_t which) const { return remotes_[which].wiimote.rumble(); }
    // Whether the game gets this one's reports.
    [[nodiscard]] bool connected(std::size_t which) const;

    Result ioctlv(const Request& r) override;

private:
    using Bytes = std::vector<std::uint8_t>;
    struct Channel {
        std::uint16_t service = 0, ours = 0, theirs = 0;
        bool open = false, we_agree = false, they_agree = false;  // its configuration
        [[nodiscard]] bool ready() const { return open && we_agree && they_agree; }
    };
    struct Remote {
        bool on = false;
        enum class Link : std::uint8_t { None, Called, Up } link = Link::None;
        std::uint32_t called = 0;  // ticks since it called
        std::vector<Channel> channels;
        Wiimote wiimote;
        std::uint16_t packets = 0;  // taken since the last event that says so
    };

    void tick();
    void pump();
    void command(std::span<const std::uint8_t> data);
    void event(std::uint8_t code, const Bytes& data);
    void complete(std::uint16_t opcode, const Bytes& data);
    void started(std::uint16_t opcode);
    void data_from_game(std::span<const std::uint8_t> packet);
    void signal(std::size_t which, std::span<const std::uint8_t> commands);
    void send(std::size_t which, std::uint16_t channel, const Bytes& data);
    void send_signal(std::size_t which, std::uint8_t code, std::uint8_t id, const Bytes& data);
    void call_service(std::size_t which, std::uint16_t service);
    void configure(std::size_t which, const Channel& channel);
    [[nodiscard]] static std::array<std::uint8_t, 6> address(std::size_t which);
    [[nodiscard]] std::size_t find(std::span<const std::uint8_t> address) const;

    Ios& ios_;
    std::array<Remote, kRemotes> remotes_;
    bool ticking_ = false, listening_ = false;
    std::deque<Bytes> events_, packets_;            // to the game
    std::deque<Request> event_waits_, packet_waits_;  // its requests for them
};

}  // namespace ezy::gc::wii
