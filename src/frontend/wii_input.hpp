#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "gc/wii/wiimote.hpp"
#include "phone_remote.hpp"

namespace ezy::frontend {

// How a Wii game is played with an Xbox pad.
enum class WiiPad : std::uint8_t {
    Auto,      // what suits the game
    Sideways,  // the remote held by both ends: the D-pad and 1 and 2
    Nunchuk,   // the remote, that points, with a Nunchuk
    GameCube,  // a GameCube controller, in the games that take one
    Phone,     // a phone, held sideways, that gives its movement (tools/phone_remote)
};
[[nodiscard]] WiiPad wii_pad_for(std::string_view game_id);
// Whether a phone that calls is the remote too, without being chosen. Not where a Nunchuk is needed.
[[nodiscard]] constexpr bool takes_phone(WiiPad style) { return style != WiiPad::Nunchuk; }

// What is held, in the names of the pad's buttons.
struct XboxState {
    bool a = false, b = false, x = false, y = false, lb = false, rb = false, view = false, menu = false;
    bool up = false, down = false, left = false, right = false;
    bool lt = false, rt = false;
    float left_x = 0, left_y = 0, right_x = 0, right_y = 0;  // -1 to 1, right and up
};

// Turns the pad into a Wii Remote (never for WiiPad::GameCube).
//   Sideways: A is 2 and X is 1; B and RB shake it; Y and LB are its A, the triggers its B; the right
//     stick tilts it.
//   Nunchuk: A and B are those; X and RB shake it; LT is Z, LB and Y are C, RT is B too; the
//     left stick is the Nunchuk's, and the right one moves what it points at.
//   Phone: as Sideways. In both, a phone that calls gives the movement, and its buttons too.
//   View and Menu are - and +.
class WiiInput {
public:
    explicit WiiInput(WiiPad style = WiiPad::Nunchuk) : style_(style) {}
    [[nodiscard]] WiiPad style() const { return style_; }
    // For the next field.
    [[nodiscard]] gc::wii::WiimoteState next(const XboxState& pad, const std::optional<PhoneState>& phone = {});
    // It points there: 0 to 1 from the top left corner.
    void point(float x, float y);

private:
    WiiPad style_;
    float x_ = 0.5F, y_ = 0.5F;
    int shaking_ = 0;        // fields left
    bool held_ = false;      // the button that shakes
};

}  // namespace ezy::frontend
