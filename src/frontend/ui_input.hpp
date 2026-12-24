#pragma once

#include <array>
#include <cstdint>
#include <string_view>
#include <vector>

// Pad and keyboard events turned into what the menus understand. No window, no SDL: the
// caller gives the time in seconds.
namespace ezy::frontend {

// The pad's buttons, named as on an Xbox pad. The first eight can be reassigned in games.
enum class PadButton : std::uint8_t { A, B, X, Y, Lb, Rb, View, Menu, Up, Down, Left, Right, Count };
inline constexpr std::size_t kAssignable = 8;

[[nodiscard]] std::string_view button_name(PadButton button);

// For each physical button, the one the console's own mapping receives. Always a permutation.
using ButtonMap = std::array<PadButton, kAssignable>;
inline constexpr ButtonMap kDefaultButtons = {PadButton::A,  PadButton::B,  PadButton::X,    PadButton::Y,
                                              PadButton::Lb, PadButton::Rb, PadButton::View, PadButton::Menu};

// Makes `physical` act as `target`; the button that did takes the other's job.
void assign(ButtonMap& map, PadButton physical, PadButton target);
// Directions and unknown buttons are never reassigned.
[[nodiscard]] PadButton mapped(const ButtonMap& map, PadButton physical);

enum class Action : std::uint8_t { None, Up, Down, Left, Right, Accept, Back, Search, Options, PrevTab, NextTab, Settings };

// Menu navigation: directions repeat while held, the other actions happen once.
class Navigator {
public:
    static constexpr double kFirstRepeat = 0.40, kNextRepeat = 0.10;
    static constexpr float kStickOn = 0.5F, kStickOff = 0.3F;

    void button(PadButton button, bool down, double now);
    void stick(float x, float y, double now);  // -1..1, y grows downwards
    [[nodiscard]] std::vector<Action> take(double now);
    void clear();

private:
    void set_direction(Action direction, double now);

    std::vector<Action> pending_;
    Action pad_ = Action::None, stick_ = Action::None;  // directions held
    Action repeating_ = Action::None;
    double next_repeat_ = 0;
};

// View and Menu held together open the pause menu: Start alone belongs to the games.
class PauseChord {
public:
    // True once each time the two come to be held.
    bool button(PadButton button, bool down);
    void clear() { view_ = menu_ = fired_ = false; }

private:
    bool view_ = false, menu_ = false, fired_ = false;
};

// SDL axis values: nothing inside the zone, and the whole range outside it.
[[nodiscard]] std::int16_t apply_dead_zone(std::int16_t value, int percent);

}  // namespace ezy::frontend
