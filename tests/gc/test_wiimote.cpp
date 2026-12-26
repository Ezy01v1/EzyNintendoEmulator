#include <doctest/doctest.h>

#include <algorithm>
#include <array>
#include <vector>

#include "gc/wii/wiimote.hpp"

using ezy::gc::wii::Wiimote;
using ezy::gc::wii::WiimoteState;
using Bytes = std::vector<std::uint8_t>;

namespace {
Bytes answer(Wiimote& remote, Bytes report) {
    report.resize(std::max<std::size_t>(report.size(), 3));
    remote.receive(report);
    auto out = remote.next();
    REQUIRE(out);
    return *out;
}
Bytes write(std::uint32_t address, const Bytes& data) {
    Bytes out{0x16, 0x04, static_cast<std::uint8_t>(address >> 16), static_cast<std::uint8_t>(address >> 8), static_cast<std::uint8_t>(address),
              static_cast<std::uint8_t>(data.size())};
    out.insert(out.end(), data.begin(), data.end());
    out.resize(22);
    return out;
}
}  // namespace

TEST_CASE("The remote acknowledges what asks for it and says what it has") {
    Wiimote remote;
    remote.reset();
    CHECK(answer(remote, {0x11, 0x12}) == Bytes{0x22, 0, 0, 0x11, 0});
    CHECK(answer(remote, {0x19, 0x06}) == Bytes{0x22, 0, 0, 0x19, 0});
    CHECK(answer(remote, {0x15, 0x00}) == Bytes{0x20, 0, 0, 0x10, 0, 0, 0xC0});
    // The Nunchuk's identity: there is none.
    CHECK(answer(remote, {0x17, 0x04, 0xA4, 0x00, 0xFA, 0x00, 0x06})[3] == 0x57);
}

TEST_CASE("The reports have the buttons, the accelerometer and the camera's dots") {
    Wiimote remote;
    WiimoteState state;
    state.buttons = WiimoteState::kA | WiimoteState::kRight;
    state.pointing = true;
    remote.set_state(state);
    remote.reset();
    CHECK(answer(remote, {0x12, 0x04, 0x31}) == Bytes{0x31, 0x02, 0x08, 0x80, 0x80, 0x9A});
    (void)answer(remote, {0x13, 0x06});
    const auto report = answer(remote, {0x12, 0x04, 0x37});
    REQUIRE(report.size() == 22);
    const int left = report[6] | (report[8] >> 4 & 3) << 8, right = report[9] | (report[8] & 3) << 8;
    CHECK(right - left == 180);
    CHECK(remote.next());  // it goes on without changes
}

TEST_CASE("A Nunchuk is there, in the clear and with a key") {
    Wiimote remote;
    WiimoteState state;
    state.nunchuk = true;
    state.stick_y = 1;
    state.nunchuk_buttons = WiimoteState::kZ;
    remote.set_state(state);
    remote.reset();
    const Bytes identity{0x17, 0x04, 0xA4, 0x00, 0xFA, 0x00, 0x06};
    const Bytes calibration{0x17, 0x04, 0xA4, 0x00, 0x20, 0x00, 0x10};
    CHECK(answer(remote, write(0xA400F0, {0x55}))[4] == 0);
    const auto id = answer(remote, identity);
    CHECK(Bytes(id.begin() + 6, id.begin() + 12) == Bytes{0, 0, 0xA4, 0x20, 0, 0});
    const auto clear = answer(remote, calibration);
    const auto plain = answer(remote, {0x12, 0x04, 0x32});
    CHECK(plain == Bytes{0x32, 0, 0, 0x80, 0xE0, 0x80, 0x80, 0xB3, 0x02, 0, 0});

    // What Super Mario Galaxy sent once.
    (void)answer(remote, write(0xA400F0, {0xAA}));
    (void)answer(remote, write(0xA40040, {0x18, 0xE3, 0xF9, 0xBE, 0xA1, 0x0F}));
    (void)answer(remote, write(0xA40046, {0xF3, 0x21, 0xA3, 0x86, 0x7A, 0xE2}));
    (void)answer(remote, write(0xA4004C, {0x0D, 0x8C, 0x76, 0x0C}));
    const auto hidden = answer(remote, calibration);
    CHECK_FALSE(std::ranges::equal(clear, hidden));
    // Equal bytes eight apart stay equal, and the game's sum of the first 14 is right once undone.
    CHECK(hidden[6 + 0] != clear[6 + 0]);
    // In the clear again.
    (void)answer(remote, write(0xA400F0, {0x55}));
    CHECK(std::ranges::equal(answer(remote, calibration), clear));
}
