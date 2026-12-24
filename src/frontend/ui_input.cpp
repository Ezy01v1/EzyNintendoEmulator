#include "ui_input.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <utility>

namespace ezy::frontend {

namespace {

Action action_of(PadButton button) {
    switch (button) {
        case PadButton::A: return Action::Accept;
        case PadButton::B: return Action::Back;
        case PadButton::X: return Action::Search;
        case PadButton::Y: return Action::Options;
        case PadButton::Lb: return Action::PrevTab;
        case PadButton::Rb: return Action::NextTab;
        case PadButton::Menu: return Action::Settings;
        case PadButton::Up: return Action::Up;
        case PadButton::Down: return Action::Down;
        case PadButton::Left: return Action::Left;
        case PadButton::Right: return Action::Right;
        default: return Action::None;
    }
}

bool is_direction(Action action) {
    return action == Action::Up || action == Action::Down || action == Action::Left || action == Action::Right;
}

}  // namespace

std::string_view button_name(PadButton button) {
    static constexpr std::array<std::string_view, 12> kNames = {"A",  "B",    "X",    "Y",      "LB",     "RB",
                                                                "View", "Menu", "Arriba", "Abajo", "Izquierda", "Derecha"};
    const auto i = static_cast<std::size_t>(button);
    return i < kNames.size() ? kNames[i] : "";
}

void assign(ButtonMap& map, PadButton physical, PadButton target) {
    const auto at = static_cast<std::size_t>(physical);
    const auto other = std::ranges::find(map, target);
    if (at >= map.size() || other == map.end()) return;
    std::swap(map[at], *other);
}

PadButton mapped(const ButtonMap& map, PadButton physical) {
    const auto at = static_cast<std::size_t>(physical);
    return at < map.size() ? map[at] : physical;
}

void Navigator::set_direction(Action direction, double now) {
    if (direction == repeating_) return;
    repeating_ = direction;
    if (direction == Action::None) return;
    pending_.push_back(direction);
    next_repeat_ = now + kFirstRepeat;
}

void Navigator::button(PadButton button, bool down, double now) {
    const Action action = action_of(button);
    if (!is_direction(action)) {
        if (down && action != Action::None) pending_.push_back(action);
        return;
    }
    if (down) pad_ = action;
    else if (pad_ == action) pad_ = Action::None;
    set_direction(pad_ != Action::None ? pad_ : stick_, now);
}

void Navigator::stick(float x, float y, double now) {
    const float reach = std::max(std::abs(x), std::abs(y));
    if (reach < kStickOff) {
        stick_ = Action::None;
    } else if (reach >= kStickOn) {
        if (std::abs(x) > std::abs(y)) stick_ = x < 0 ? Action::Left : Action::Right;
        else stick_ = y < 0 ? Action::Up : Action::Down;
    }
    set_direction(pad_ != Action::None ? pad_ : stick_, now);
}

std::vector<Action> Navigator::take(double now) {
    if (repeating_ != Action::None && now >= next_repeat_) {
        pending_.push_back(repeating_);  // one per call: after a stall it does not run away
        next_repeat_ = now + kNextRepeat;
    }
    return std::exchange(pending_, {});
}

void Navigator::clear() {
    pending_.clear();
    pad_ = stick_ = repeating_ = Action::None;
}

bool PauseChord::button(PadButton button, bool down) {
    if (button == PadButton::View) view_ = down;
    if (button == PadButton::Menu) menu_ = down;
    if (!view_ && !menu_) fired_ = false;
    if (!view_ || !menu_ || fired_) return false;
    fired_ = true;
    return true;
}

std::int16_t apply_dead_zone(std::int16_t value, int percent) {
    const double zone = std::clamp(percent, 0, 90) / 100.0, size = std::min(1.0, std::abs(value / 32767.0));
    if (size <= zone) return 0;
    const double out = (size - zone) / (1.0 - zone) * 32767.0;
    return static_cast<std::int16_t>(std::lround(value < 0 ? -out : out));
}

}  // namespace ezy::frontend
