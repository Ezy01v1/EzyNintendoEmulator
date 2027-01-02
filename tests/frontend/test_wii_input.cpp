#include <doctest/doctest.h>

#include "wii_input.hpp"

using namespace ezy::frontend;
using State = ezy::gc::wii::WiimoteState;

TEST_CASE("Each Wii game gets the way to hold the remote that suits it") {
    CHECK(wii_pad_for("SMNE01") == WiiPad::Sideways);
    CHECK(wii_pad_for("RMCE01") == WiiPad::GameCube);
    CHECK(wii_pad_for("RMGE01") == WiiPad::Nunchuk);
    CHECK(wii_pad_for("") == WiiPad::Nunchuk);
}

TEST_CASE("Held sideways, the remote's cross is turned") {
    WiiInput input(WiiPad::Sideways);
    CHECK(input.next({.right = true}).buttons == State::kDown);
    CHECK(input.next({.up = true}).buttons == State::kRight);
    CHECK(input.next({.a = true, .left_x = -1}).buttons == (State::kTwo | State::kUp));
    CHECK_FALSE(input.next({}).nunchuk);
}

TEST_CASE("Held sideways, the right stick lowers the end on its side") {
    // As Mario Kart Wii's wheel turns: the remote's back, at the right, goes down.
    WiiInput input(WiiPad::Sideways);
    CHECK(input.next({.right_x = 1}).acceleration[1] < -0.5F);
    CHECK(input.next({.right_x = -1}).acceleration[1] > 0.5F);
    CHECK(input.next({}).acceleration == std::array<float, 3>{0, 0, 1});
}

TEST_CASE("The right stick moves the pointer and it stays there") {
    WiiInput input(WiiPad::Nunchuk);
    CHECK(input.next({}).point_x == 0.5F);
    for (int i = 0; i < 10; ++i) (void)input.next({.right_x = 1});
    const auto moved = input.next({});
    CHECK(moved.point_x > 0.6F);
    CHECK(moved.point_y == 0.5F);
    for (int i = 0; i < 100; ++i) (void)input.next({.right_x = 1});
    CHECK(input.next({}).point_x == 1.0F);
    input.point(0.25F, 2);
    CHECK(input.next({}).point_x == 0.25F);
    CHECK(input.next({}).point_y == 1.0F);
}

TEST_CASE("A short press shakes the remote for a while") {
    WiiInput input(WiiPad::Nunchuk);
    CHECK(input.next({.x = true}).acceleration[0] != 0);
    int shaken = 0;
    for (int i = 0; i < 60; ++i) shaken += input.next({}).acceleration[0] != 0;
    CHECK(shaken > 8);
    CHECK(shaken < 30);
    CHECK(input.next({}).acceleration[2] == 1.0F);
}
