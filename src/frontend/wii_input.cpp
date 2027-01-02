#include "wii_input.hpp"

#include <algorithm>
#include <array>
#include <cmath>

namespace ezy::frontend {

WiiPad wii_pad_for(std::string_view game_id) {
    constexpr std::array<std::pair<std::string_view, WiiPad>, 6> kGames{{
        {"SMN", WiiPad::Sideways},  // New Super Mario Bros. Wii
        {"SUK", WiiPad::Sideways},  // Kirby's Return to Dream Land
        {"SF8", WiiPad::Sideways},  // Donkey Kong Country Returns
        {"R8P", WiiPad::Sideways},  // Super Paper Mario
        {"RMC", WiiPad::GameCube},  // Mario Kart Wii
        {"RSB", WiiPad::GameCube},  // Super Smash Bros. Brawl
    }};
    for (const auto& [id, style] : kGames)
        if (game_id.starts_with(id)) return style;
    return WiiPad::Nunchuk;
}

void WiiInput::point(float x, float y) {
    x_ = std::clamp(x, 0.0F, 1.0F);
    y_ = std::clamp(y, 0.0F, 1.0F);
}

gc::wii::WiimoteState WiiInput::next(const XboxState& pad, const std::optional<PhoneState>& phone) {
    using State = gc::wii::WiimoteState;
    State s;
    const auto press = [&](bool on, std::uint16_t button) { if (on) s.buttons = static_cast<std::uint16_t>(s.buttons | button); };
    constexpr float kPushed = 0.5F;
    press(pad.view, State::kMinus);
    press(pad.menu, State::kPlus);
    bool shake = pad.rb;
    if (style_ == WiiPad::Sideways || style_ == WiiPad::Phone) {
        // Its top is at the left.
        press(pad.up || pad.left_y > kPushed, State::kRight);
        press(pad.down || pad.left_y < -kPushed, State::kLeft);
        press(pad.left || pad.left_x < -kPushed, State::kUp);
        press(pad.right || pad.left_x > kPushed, State::kDown);
        press(pad.a, State::kTwo);
        press(pad.x, State::kOne);
        press(pad.y || pad.lb, State::kA);
        press(pad.lt || pad.rt, State::kB);
        shake |= pad.b;
        const float tilt = pad.right_x * 0.9F;
        s.acceleration = {0, std::sin(-tilt), std::cos(tilt)};
        if (phone) {
            press(true, phone->buttons);
            s.acceleration = phone->acceleration;
        }
    } else {
        press(pad.up, State::kUp);
        press(pad.down, State::kDown);
        press(pad.left, State::kLeft);
        press(pad.right, State::kRight);
        press(pad.a, State::kA);
        press(pad.b || pad.rt, State::kB);
        shake |= pad.x;
        s.nunchuk = true;
        if (pad.lt) s.nunchuk_buttons |= State::kZ;
        if (pad.lb || pad.y) s.nunchuk_buttons |= State::kC;
        s.stick_x = pad.left_x;
        s.stick_y = pad.left_y;
        constexpr float kAcross = 0.022F;  // of the screen in a field, at most
        point(x_ + pad.right_x * std::abs(pad.right_x) * kAcross, y_ - pad.right_y * std::abs(pad.right_y) * kAcross * 1.4F);
        s.pointing = true;
        s.point_x = x_;
        s.point_y = y_;
    }
    // A press shakes it for a moment, however short it is.
    constexpr int kShake = 16;
    if (shake && !held_) shaking_ = kShake;
    held_ = shake;
    if (shaking_ > 0 || shake) {
        const bool there = ((shaking_ > 0 ? shaking_-- : 2) & 2) != 0;
        s.acceleration = {there ? 2.5F : -2.5F, 0, there ? 3.0F : -1.0F};
    }
    return s;
}

}  // namespace ezy::frontend
