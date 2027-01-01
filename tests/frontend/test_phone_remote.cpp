#include <doctest/doctest.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>

#include <bit>
#include <limits>
#include <thread>
#include <vector>

#include "phone_remote.hpp"
#include "wii_input.hpp"

using namespace ezy::frontend;
using State = ezy::gc::wii::WiimoteState;

namespace {
std::vector<std::uint8_t> message(std::uint32_t number, std::uint16_t buttons, std::array<float, 3> g) {
    std::vector<std::uint8_t> out{'E', 'Z', 'P', '1'};
    const auto put = [&](std::uint32_t v, int bytes) { for (int i = 0; i < bytes; ++i) out.push_back(static_cast<std::uint8_t>(v >> 8 * i)); };
    put(number, 4), put(buttons, 2), put(0, 2);
    for (const float v : g) put(std::bit_cast<std::uint32_t>(v), 4);
    return out;
}
}  // namespace

TEST_CASE("A phone's message is read, and what a remote cannot do is left out") {
    const auto state = parse_phone_message(message(7, State::kTwo | State::kLeft | State::kHome | 0x0020, {0.5F, -9, 1}));
    REQUIRE(state);
    CHECK(state->number == 7);
    CHECK(state->buttons == (State::kTwo | State::kLeft));
    CHECK(state->acceleration == std::array<float, 3>{0.5F, -4, 1});
    auto bad = message(1, 0, {0, 0, 1});
    bad[0] = 'X';
    CHECK_FALSE(parse_phone_message(bad));
    CHECK_FALSE(parse_phone_message(std::span(bad).first(10)));
    CHECK_FALSE(parse_phone_message({}));
    CHECK_FALSE(parse_phone_message(message(1, 0, {std::numeric_limits<float>::quiet_NaN(), 0, 1})));
}

TEST_CASE("The phone holds the remote sideways, together with the pad") {
    WiiInput input(WiiPad::Phone);
    const PhoneState phone{1, State::kTwo, {0, 0.5F, 0.8F}};
    const auto both = input.next({.right = true}, phone);
    CHECK(both.buttons == (State::kTwo | State::kDown));
    CHECK(both.acceleration == phone.acceleration);
    CHECK_FALSE(both.nunchuk);
    CHECK(input.next({.right = true}).acceleration == std::array<float, 3>{0, 0, 1});  // without it, the pad alone
}

TEST_CASE("The phone is taken without being chosen, where a remote held sideways will do") {
    CHECK(takes_phone(WiiPad::Phone));
    CHECK(takes_phone(wii_pad_for("SMNE01")));
    CHECK(takes_phone(wii_pad_for("RMCE01")));         // beside the GameCube pad
    CHECK_FALSE(takes_phone(wii_pad_for("RMGE01")));  // it needs the Nunchuk

    WiiInput input(WiiPad::Sideways);
    const PhoneState phone{1, State::kTwo, {-0.8F, 0.5F, 0}};
    const auto both = input.next({.right = true}, phone);
    CHECK(both.buttons == (State::kTwo | State::kDown));
    CHECK(both.acceleration == phone.acceleration);
}

TEST_CASE("The phone is heard, answered, and gone when it falls silent") {
    PhoneRemote remote(0);
    REQUIRE(remote.port() != 0);
    CHECK_FALSE(remote.poll(false));
    const auto phone = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    to.sin_port = htons(remote.port());
    DWORD wait = 2000;
    setsockopt(phone, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&wait), sizeof wait);
    const auto send = [&](const std::vector<std::uint8_t>& bytes) {
        sendto(phone, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()), 0, reinterpret_cast<const sockaddr*>(&to), sizeof to);
    };
    send(message(1, 0, {0, 0, 1}));
    send(message(0x01020304, State::kOne, {0, 1, 0}));
    std::optional<PhoneState> state;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 200 && (!state || state->number == 1); ++i) {
        state = remote.poll(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    REQUIRE(state);
    CHECK(*state == PhoneState{0x01020304, State::kOne, {0, 1, 0}});
    std::array<char, 16> answer{};
    int size = 0;
    do size = recv(phone, answer.data(), static_cast<int>(answer.size()), 0);
    while (size == 9 && answer[4] == 1);
    REQUIRE(size == 9);
    CHECK(std::string_view(answer.data(), 9) == std::string_view("EZR1\x04\x03\x02\x01\x01", 9));
    CHECK(remote.poll(false, start + std::chrono::milliseconds(100)));
    CHECK_FALSE(remote.poll(false, std::chrono::steady_clock::now() + std::chrono::seconds(1)));
    closesocket(phone);
}
