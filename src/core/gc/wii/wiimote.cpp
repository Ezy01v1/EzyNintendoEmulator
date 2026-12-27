#include "gc/wii/wiimote.hpp"

#include "gc/wii/extension_tables.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

namespace ezy::gc::wii {

namespace {
constexpr std::size_t kEeprom = 0x1700;
// The accelerometers: what they give, of 1023, without weight and what one gravity adds.
constexpr int kZero = 0x80 << 2, kGravity = (0x9A - 0x80) << 2;
constexpr int kNunchukZero = 0x80 << 2, kNunchukGravity = (0xB3 - 0x80) << 2;

int measured(float g, int zero, int gravity) {
    return std::clamp(zero + static_cast<int>(std::lround(g * static_cast<float>(gravity))), 0, 1023);
}

// The last bytes are checks of the ones before.
void put_check(std::span<std::uint8_t> bytes, std::size_t checks) {
    std::uint8_t sum = 0x55;
    for (const auto byte : bytes.first(bytes.size() - checks)) sum = static_cast<std::uint8_t>(sum + byte);
    bytes[bytes.size() - checks] = sum;
    if (checks > 1) bytes.back() = static_cast<std::uint8_t>(sum + 0x55);
}
}  // namespace

Wiimote::Wiimote() : eeprom_(kEeprom) {
    for (const std::size_t at : {0x00u, 0x0Bu}) {
        constexpr std::array<std::uint8_t, 11> kCamera{0xA1, 0xAA, 0x8B, 0x99, 0xAE, 0x9E, 0x78, 0x30, 0xA7, 0x74, 0x00};
        std::ranges::copy(kCamera, eeprom_.begin() + static_cast<std::ptrdiff_t>(at));
        put_check(std::span(eeprom_).subspan(at, kCamera.size()), 1);
    }
    for (const std::size_t at : {0x16u, 0x20u}) {
        constexpr std::array<std::uint8_t, 10> kAcceleration{0x80, 0x80, 0x80, 0, 0x9A, 0x9A, 0x9A, 0, 0x40, 0};
        std::ranges::copy(kAcceleration, eeprom_.begin() + static_cast<std::ptrdiff_t>(at));
        put_check(std::span(eeprom_).subspan(at, kAcceleration.size()), 1);
    }
    for (const std::size_t at : {0x20u, 0x30u}) {
        constexpr std::array<std::uint8_t, 16> kNunchuk{0x80, 0x80, 0x80, 0, 0xB3, 0xB3, 0xB3, 0, 0xE0, 0x20, 0x80, 0xE0, 0x20, 0x80, 0, 0};
        std::ranges::copy(kNunchuk, extension_.begin() + static_cast<std::ptrdiff_t>(at));
        put_check(std::span(extension_).subspan(at, kNunchuk.size()), 2);
    }
    constexpr std::array<std::uint8_t, 6> kIdentity{0, 0, 0xA4, 0x20, 0, 0};
    std::ranges::copy(kIdentity, extension_.begin() + 0xFA);
}

void Wiimote::reset() {
    answers_.clear();
    leds_ = 0;
    mode_ = 0x30;
    key_.reset();
    rumble_ = continuous_ = infrared_ = speaker_on_ = false;
    nunchuk_ = state_.nunchuk;
}

void Wiimote::put_buttons(std::vector<std::uint8_t>& out) const {
    out.push_back(static_cast<std::uint8_t>(state_.buttons & 0x1F));
    out.push_back(static_cast<std::uint8_t>(state_.buttons >> 8 & 0x9F));
}

void Wiimote::put_acceleration(std::vector<std::uint8_t>& out) const {
    std::array<int, 3> a;
    for (std::size_t i = 0; i < 3; ++i) a[i] = measured(state_.acceleration[i], kZero, kGravity);
    out[1] |= static_cast<std::uint8_t>((a[0] & 3) << 5);
    out[2] |= static_cast<std::uint8_t>((a[1] & 2) << 4 | (a[2] & 2) << 5);
    for (const int value : a) out.push_back(static_cast<std::uint8_t>(value >> 2));
}

// The camera sees the two ends of the sensor bar: what it points at moves them the other way.
void Wiimote::put_infrared(std::vector<std::uint8_t>& out, unsigned bytes) const {
    constexpr int kWidth = 1024, kHeight = 768, kApart = 90;
    struct Dot {
        int x, y;
    };
    std::array<Dot, 2> dots{{{1023, 1023}, {1023, 1023}}};
    if (infrared_ && state_.pointing) {
        // So that Super Mario Galaxy's pointer is there, with the bar above the screen.
        const float x = kWidth / 2.0F + (0.5F - state_.point_x) * 455 + 38, y = kHeight / 2.0F + (state_.point_y - 0.5F) * 457 + 91;
        for (int i = 0; i < 2; ++i) {
            const Dot dot{static_cast<int>(x) + (i ? kApart : -kApart), static_cast<int>(y)};
            if (dot.x >= 0 && dot.x < kWidth && dot.y >= 0 && dot.y < kHeight) dots[static_cast<std::size_t>(i)] = dot;
        }
    }
    if (bytes == 12) {  // three bytes each of four dots
        for (std::size_t i = 0; i < 4; ++i) {
            if (i >= dots.size() || dots[i].y == 1023) {
                out.insert(out.end(), 3, 0xFF);
                continue;
            }
            out.push_back(static_cast<std::uint8_t>(dots[i].x));
            out.push_back(static_cast<std::uint8_t>(dots[i].y));
            out.push_back(static_cast<std::uint8_t>((dots[i].y >> 8) << 6 | (dots[i].x >> 8) << 4 | 3));
        }
        return;
    }
    const auto [a, b] = dots;  // five bytes each of two pairs
    out.push_back(static_cast<std::uint8_t>(a.x));
    out.push_back(static_cast<std::uint8_t>(a.y));
    out.push_back(static_cast<std::uint8_t>((a.y >> 8) << 6 | (a.x >> 8) << 4 | (b.y >> 8) << 2 | b.x >> 8));
    out.push_back(static_cast<std::uint8_t>(b.x));
    out.push_back(static_cast<std::uint8_t>(b.y));
    out.insert(out.end(), 5, 0xFF);
}

void Wiimote::put_extension(std::vector<std::uint8_t>& out, unsigned bytes) const {
    const auto from = out.size();
    if (nunchuk_) {
        const auto stick = [](float v) { return static_cast<std::uint8_t>(std::clamp(0x80 + static_cast<int>(std::lround(v * 0x60)), 0, 255)); };
        std::array<int, 3> a;
        for (std::size_t i = 0; i < 3; ++i) a[i] = measured(state_.nunchuk_acceleration[i], kNunchukZero, kNunchukGravity);
        out.push_back(stick(state_.stick_x));
        out.push_back(stick(state_.stick_y));
        for (const int value : a) out.push_back(static_cast<std::uint8_t>(value >> 2));
        out.push_back(static_cast<std::uint8_t>((a[2] & 3) << 6 | (a[1] & 3) << 4 | (a[0] & 3) << 2 | (~state_.nunchuk_buttons & 3)));
    }
    out.resize(from + bytes);
    if (nunchuk_) encrypt(std::span(out).subspan(from), 0);
}

void Wiimote::status() {
    std::vector<std::uint8_t> out{0x20};
    put_buttons(out);
    out.push_back(static_cast<std::uint8_t>(leds_ << 4 | (infrared_ ? 8 : 0) | (speaker_on_ ? 4 : 0) | (nunchuk_ ? 2 : 0)));
    out.insert(out.end(), {0, 0, 0xC0});  // the battery is full
    answers_.push_back(std::move(out));
}

void Wiimote::acknowledge(std::uint8_t report, std::uint8_t error) {
    std::vector<std::uint8_t> out{0x22};
    put_buttons(out);
    out.push_back(report);
    out.push_back(error);
    answers_.push_back(std::move(out));
}

std::uint8_t* Wiimote::memory(bool registers, std::uint32_t address, std::uint32_t size) {
    if (!registers) {
        address &= 0xFFFF;
        return address + size <= eeprom_.size() ? eeprom_.data() + address : nullptr;
    }
    const auto low = address & 0xFF;
    if (low + size > 256) return nullptr;
    switch (address >> 16 & 0xFE) {
        case 0xA2: return speaker_.data() + low;
        case 0xA4: return nunchuk_ ? extension_.data() + low : nullptr;
        case 0xB0: return camera_.data() + low;
        default: return nullptr;  // 0xA6, a Motion Plus: there is none
    }
}

void Wiimote::read_memory(std::span<const std::uint8_t> what) {
    const bool registers = (what[0] & 4) != 0;
    std::uint32_t address = std::uint32_t{what[1]} << 16 | std::uint32_t{what[2]} << 8 | what[3];
    std::uint32_t size = std::uint32_t{what[4]} << 8 | what[5];
    while (size) {
        const auto part = std::min(size, 16u);
        const auto* const data = memory(registers, address, part);
        std::vector<std::uint8_t> out{0x21};
        put_buttons(out);
        out.push_back(static_cast<std::uint8_t>((part - 1) << 4 | (data ? 0 : registers ? 7 : 8)));
        out.push_back(static_cast<std::uint8_t>(address >> 8));
        out.push_back(static_cast<std::uint8_t>(address));
        out.resize(22);
        if (data) std::copy_n(data, part, out.begin() + 6);
        if (data && registers && (address >> 16 & 0xFE) == 0xA4) encrypt(std::span(out).subspan(6, part), address & 0xFF);
        answers_.push_back(std::move(out));
        if (!data) return;
        address += part;
        size -= part;
    }
}

void Wiimote::write_memory(std::span<const std::uint8_t> what) {
    const std::uint32_t address = std::uint32_t{what[1]} << 16 | std::uint32_t{what[2]} << 8 | what[3];
    const auto size = std::min<std::uint32_t>(what[4], 16);
    auto* const to = memory((what[0] & 4) != 0, address, size);
    if (to) std::copy_n(what.begin() + 5, size, to);
    if (to && (address >> 16 & 0xFE) == 0xA4) {
        const auto low = address & 0xFF;
        if (low == 0xF0 && what[5] == 0x55) key_.reset();  // in the clear, as it starts
        if (low < 0x50 && low + size > 0x4F) set_key();    // the last of the key's 16 bytes
    }
    acknowledge(0x16, to ? 0 : 7);
}

// The game sends ten random bytes and six made from them and from one of seven rows of constants, but
// not which one: that says which two tables make the key (as Dolphin's WiimoteEmu/Encryption.cpp,
// read on 2026-12-26).
void Wiimote::set_key() {
    static constexpr std::array<std::array<std::uint8_t, 6>, 7> kRows{{{0xA8, 0x77, 0xA6, 0xE0, 0xF7, 0x43},
                                                                       {0x5A, 0x35, 0x85, 0xE2, 0x72, 0x97},
                                                                       {0x8F, 0xB7, 0x1A, 0x62, 0x87, 0x38},
                                                                       {0x0D, 0x67, 0xC7, 0xBE, 0x4F, 0x3E},
                                                                       {0x20, 0x76, 0x37, 0x8F, 0x68, 0xB7},
                                                                       {0xA9, 0x26, 0x3F, 0x2B, 0x10, 0xE3},
                                                                       {0x30, 0x7E, 0x90, 0x0E, 0x85, 0x0A}}};
    // The bytes of the random part that make each byte of the other one: exclusive or, turn, subtract, exclusive or.
    static constexpr std::array<std::array<std::uint8_t, 4>, 6> kSteps{{{5, 2, 9, 4}, {1, 0, 5, 7}, {6, 8, 2, 0}, {4, 7, 3, 2}, {1, 6, 3, 4}, {7, 8, 5, 9}}};
    std::array<std::uint8_t, 10> random, mixed;
    std::array<std::uint8_t, 6> made;
    for (std::size_t i = 0; i < random.size(); ++i) random[i] = extension_[0x49 - i];
    for (std::size_t i = 0; i < made.size(); ++i) made[i] = extension_[0x4F - i];
    for (std::size_t i = 0; i < random.size(); ++i) mixed[i] = kKeyTable[random[i]];
    key_.reset();
    for (std::size_t row = 0; row < kRows.size(); ++row) {
        const auto matches = [&](std::size_t i) {
            const auto& s = kSteps[i];
            const auto turned = std::rotr(static_cast<std::uint8_t>(kRows[row][i] ^ mixed[s[0]]), mixed[s[1]] & 7);
            return static_cast<std::uint8_t>(static_cast<std::uint8_t>(turned - mixed[s[2]]) ^ mixed[s[3]]) == made[i];
        };
        bool all = true;
        for (std::size_t i = 0; i < made.size(); ++i) all = all && matches(i);
        if (!all) continue;
        const auto &a = kDataTables[row], &b = kDataTables[row + 1];
        key_ = Key{{static_cast<std::uint8_t>(a[made[4]] ^ b[random[3]]), static_cast<std::uint8_t>(a[made[2]] ^ b[random[5]]),
                    static_cast<std::uint8_t>(a[made[5]] ^ b[random[7]]), static_cast<std::uint8_t>(a[made[0]] ^ b[random[2]]),
                    static_cast<std::uint8_t>(a[made[1]] ^ b[random[4]]), static_cast<std::uint8_t>(a[made[3]] ^ b[random[9]]),
                    static_cast<std::uint8_t>(a[random[0]] ^ b[random[6]]), static_cast<std::uint8_t>(a[random[1]] ^ b[random[8]])},
                   {static_cast<std::uint8_t>(a[made[0]] ^ b[random[1]]), static_cast<std::uint8_t>(a[made[5]] ^ b[random[4]]),
                    static_cast<std::uint8_t>(a[made[3]] ^ b[random[0]]), static_cast<std::uint8_t>(a[made[2]] ^ b[random[9]]),
                    static_cast<std::uint8_t>(a[made[4]] ^ b[random[7]]), static_cast<std::uint8_t>(a[made[1]] ^ b[random[8]]),
                    static_cast<std::uint8_t>(a[random[3]] ^ b[random[5]]), static_cast<std::uint8_t>(a[random[2]] ^ b[random[6]])}};
        return;
    }
}

void Wiimote::encrypt(std::span<std::uint8_t> bytes, std::uint32_t address) const {
    if (!key_) return;
    for (auto& byte : bytes) {
        const auto i = address++ & 7;
        byte = static_cast<std::uint8_t>(static_cast<std::uint8_t>(byte - key_->subtract[i]) ^ key_->mix[i]);
    }
}

void Wiimote::receive(std::span<const std::uint8_t> report) {
    if (report.empty()) return;
    std::array<std::uint8_t, 21> data{};
    std::copy_n(report.begin() + 1, std::min(report.size() - 1, data.size()), data.begin());
    rumble_ = (data[0] & 1) != 0;  // in all of them
    const auto number = report[0];
    switch (number) {
        case 0x10: case 0x19: break;  // to rumble; the speaker's silence
        case 0x11: leds_ = data[0] >> 4; break;
        case 0x12:
            continuous_ = (data[0] & 4) != 0;
            mode_ = data[1];
            sent_.buttons = 0xFFFF;  // send one now
            break;
        case 0x13: case 0x1A: infrared_ = (data[0] & 4) != 0; break;
        case 0x14: speaker_on_ = (data[0] & 4) != 0; break;
        case 0x15: status(); return;
        case 0x16: write_memory(data); return;
        case 0x17: read_memory(data); return;
        default: return;
    }
    if (data[0] & 2) acknowledge(number, 0);
}

std::optional<std::vector<std::uint8_t>> Wiimote::next() {
    if (state_.nunchuk != nunchuk_) {  // plugged in or out: it stops until the game asks again
        nunchuk_ = state_.nunchuk;
        status();
        mode_ = 0;
    }
    if (!answers_.empty()) {
        auto out = std::move(answers_.front());
        answers_.pop_front();
        return out;
    }
    if (mode_ < 0x30 || (!continuous_ && state_ == sent_)) return std::nullopt;
    sent_ = state_;
    std::vector<std::uint8_t> out{mode_};
    if (mode_ != 0x3D) put_buttons(out);
    switch (mode_) {
        case 0x30: break;
        case 0x31: put_acceleration(out); break;
        case 0x32: put_extension(out, 8); break;
        case 0x33: put_acceleration(out); put_infrared(out, 12); break;
        case 0x34: put_extension(out, 19); break;
        case 0x35: put_acceleration(out); put_extension(out, 16); break;
        case 0x36: put_infrared(out, 10); put_extension(out, 9); break;
        case 0x37: put_acceleration(out); put_infrared(out, 10); put_extension(out, 6); break;
        case 0x3D: put_extension(out, 21); break;
        default: return std::nullopt;
    }
    return out;
}

}  // namespace ezy::gc::wii
