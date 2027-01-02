#include "phone_remote.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <iostream>

#include "gc/wii/wiimote.hpp"

namespace ezy::frontend {

namespace {
std::uint32_t read32(std::span<const std::uint8_t> bytes, std::size_t at) {
    return bytes[at] | std::uint32_t{bytes[at + 1]} << 8 | std::uint32_t{bytes[at + 2]} << 16 | std::uint32_t{bytes[at + 3]} << 24;
}
}  // namespace

std::optional<PhoneState> parse_phone_message(std::span<const std::uint8_t> bytes) {
    constexpr std::array<std::uint8_t, 4> kName{'E', 'Z', 'P', '1'};
    if (bytes.size() != kPhoneMessage || !std::ranges::equal(bytes.first(4), kName)) return std::nullopt;
    using State = gc::wii::WiimoteState;
    // Not HOME: its menu has not been tried.
    constexpr std::uint16_t kButtons = State::kLeft | State::kRight | State::kDown | State::kUp | State::kPlus | State::kMinus |
                                       State::kOne | State::kTwo | State::kA | State::kB;
    PhoneState state;
    state.number = read32(bytes, 4);
    state.buttons = static_cast<std::uint16_t>((bytes[8] | bytes[9] << 8) & kButtons);
    for (std::size_t i = 0; i < 3; ++i) {
        const auto g = std::bit_cast<float>(read32(bytes, 12 + 4 * i));
        if (!std::isfinite(g)) return std::nullopt;
        state.acceleration[i] = std::clamp(g, -4.0F, 4.0F);
    }
    return state;
}

PhoneRemote::PhoneRemote(std::uint16_t port) : socket_(INVALID_SOCKET) {
    WSADATA data;
    started_ = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    if (!started_) return;
    socket_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in here{};
    here.sin_family = AF_INET;
    here.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    here.sin_port = htons(port);
    int size = sizeof here;
    u_long no_wait = 1;
    if (socket_ == INVALID_SOCKET || bind(socket_, reinterpret_cast<const sockaddr*>(&here), size) != 0 ||
        ioctlsocket(socket_, FIONBIO, &no_wait) != 0 || getsockname(socket_, reinterpret_cast<sockaddr*>(&here), &size) != 0) {
        std::cerr << "Warning: cannot listen to the phone on port " << port << " (is another game open?)\n";
        return;
    }
    port_ = ntohs(here.sin_port);
}

PhoneRemote::~PhoneRemote() {
    if (socket_ != INVALID_SOCKET) closesocket(socket_);
    if (started_) WSACleanup();
}

std::optional<PhoneState> PhoneRemote::poll(bool rumble, std::chrono::steady_clock::time_point now) {
    if (port_ == 0) return std::nullopt;
    sockaddr_in from{};
    bool heard = false;
    // All that has come: after a pause there may be many. An error may be an answer nobody took.
    for (int i = 0; i < 4096; ++i) {
        std::array<std::uint8_t, 64> bytes;
        sockaddr_in sender{};
        int size = sizeof sender;
        const int count = recvfrom(socket_, reinterpret_cast<char*>(bytes.data()), static_cast<int>(bytes.size()), 0,
                                   reinterpret_cast<sockaddr*>(&sender), &size);
        if (count < 0) {
            if (WSAGetLastError() == WSAEWOULDBLOCK) break;
            continue;
        }
        if (const auto state = parse_phone_message(std::span(bytes).first(static_cast<std::size_t>(count)))) {
            last_ = state;
            heard_ = now;
            from = sender;
            heard = true;
        }
    }
    if (heard) {
        const auto n = last_->number;
        const std::array<std::uint8_t, 9> answer{'E', 'Z', 'R', '1', static_cast<std::uint8_t>(n), static_cast<std::uint8_t>(n >> 8),
                                                 static_cast<std::uint8_t>(n >> 16), static_cast<std::uint8_t>(n >> 24), rumble};
        sendto(socket_, reinterpret_cast<const char*>(answer.data()), static_cast<int>(answer.size()), 0,
               reinterpret_cast<const sockaddr*>(&from), sizeof from);
    }
    if (last_ && now - heard_ > kSilence) last_.reset();
    return last_;
}

}  // namespace ezy::frontend
