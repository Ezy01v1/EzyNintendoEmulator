#include <doctest/doctest.h>

#include "ui_input.hpp"

using namespace ezy::frontend;
using Actions = std::vector<Action>;

TEST_CASE("a held direction repeats and the other buttons do not") {
    Navigator nav;
    nav.button(PadButton::Down, true, 0.0);
    CHECK(nav.take(0.0) == Actions{Action::Down});
    CHECK(nav.take(0.39).empty());
    CHECK(nav.take(0.41) == Actions{Action::Down});
    CHECK(nav.take(0.45).empty());
    CHECK(nav.take(0.52) == Actions{Action::Down});
    CHECK(nav.take(5.0) == Actions{Action::Down});  // a stall is one step, not fifty
    nav.button(PadButton::Down, false, 5.0);
    CHECK(nav.take(9.0).empty());
    nav.button(PadButton::A, true, 9.0);
    CHECK(nav.take(9.0) == Actions{Action::Accept});
    CHECK(nav.take(20.0).empty());
}

TEST_CASE("the stick moves once until it comes back") {
    Navigator nav;
    nav.stick(0.45F, 0, 0);
    CHECK(nav.take(0).empty());
    nav.stick(0.6F, 0.1F, 0);
    nav.stick(0.4F, 0.1F, 0.1);  // still held
    nav.stick(0.6F, 0.1F, 0.2);
    CHECK(nav.take(0.2) == Actions{Action::Right});
    nav.stick(0.1F, 0, 0.3);
    nav.stick(0, -0.9F, 0.3);
    CHECK(nav.take(0.3) == Actions{Action::Up});
}

TEST_CASE("clear forgets what is held") {
    Navigator nav;
    nav.button(PadButton::Up, true, 0);
    nav.button(PadButton::A, true, 0);
    nav.clear();
    CHECK(nav.take(10).empty());
}

TEST_CASE("View and Menu together, in either order, once") {
    PauseChord chord;
    CHECK_FALSE(chord.button(PadButton::Menu, true));
    CHECK_FALSE(chord.button(PadButton::A, true));
    CHECK(chord.button(PadButton::View, true));
    CHECK_FALSE(chord.button(PadButton::View, false));
    CHECK_FALSE(chord.button(PadButton::View, true));  // Menu was never released
    CHECK_FALSE(chord.button(PadButton::View, false));
    CHECK_FALSE(chord.button(PadButton::Menu, false));
    CHECK_FALSE(chord.button(PadButton::View, true));
    CHECK(chord.button(PadButton::Menu, true));
}

TEST_CASE("the dead zone hides small movements and keeps the whole range") {
    CHECK(apply_dead_zone(3276, 15) == 0);
    CHECK(apply_dead_zone(32767, 15) == 32767);
    CHECK(apply_dead_zone(-32768, 15) == -32767);
    CHECK(apply_dead_zone(-3276, 15) == 0);
    CHECK(apply_dead_zone(1000, 0) == 1000);
    CHECK(apply_dead_zone(6000, 15) > 0);
}

TEST_CASE("assigning a button swaps two of them") {
    ButtonMap map = kDefaultButtons;
    assign(map, PadButton::A, PadButton::X);
    CHECK(mapped(map, PadButton::A) == PadButton::X);
    CHECK(mapped(map, PadButton::X) == PadButton::A);
    assign(map, PadButton::B, PadButton::X);
    CHECK(mapped(map, PadButton::B) == PadButton::X);
    CHECK(mapped(map, PadButton::A) == PadButton::B);
    CHECK(mapped(map, PadButton::Up) == PadButton::Up);
    assign(map, PadButton::Up, PadButton::A);  // directions stay
    CHECK(mapped(map, PadButton::Up) == PadButton::Up);
}
