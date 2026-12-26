#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>

#include "settings.hpp"

namespace fs = std::filesystem;
using namespace ezy::frontend;

TEST_CASE("settings survive being written and read") {
    Settings s;
    s.folders = {"E:/Juegos \xC3\xB1", "D:/a=b"};
    s.image.gc_scale = 2;
    s.image.gc_textures = false;
    s.game_volume = 35;
    s.mute = true;
    s.animations = false;
    s.covers_online = false;
    assign(s.buttons[static_cast<std::size_t>(Console::N64)], PadButton::A, PadButton::X);
    auto& game = s.games["E:/Juegos \xC3\xB1/Pok\xC3\xA9mon.gbc"];
    game.last_played = 1'800'000'000;
    game.seconds = 4800;
    game.favorite = true;
    game.cover = "E:/portada=1.png";
    game.image = ImageSettings{.gc_scale = 4, .n64_fast = true};
    s.games["E:/otro/Pok\xC3\xA9mon.gbc"].hidden = true;  // the same name elsewhere is another game
    CHECK(parse_settings(format_settings(s)) == s);
}

TEST_CASE("unknown keys and bad values keep the defaults") {
    const Settings s = parse_settings(
        "# EzyNintendo settings\r\nnew_thing=7\r\ngame_volume=900\r\nmenu_volume=abc\r\nmute=maybe\r\n"
        "gc_scale=0\r\nbuttons2=0,0,2,3,4,5,6,7\r\nbuttons9=1,0,2,3,4,5,6,7\r\nfolder=C:/x\r\nfolder=C:/x\r\nnonsense\r\n");
    CHECK(s.game_volume == 100);
    CHECK(s.menu_volume == 50);
    CHECK_FALSE(s.mute);
    CHECK(s.image.gc_scale == 1);
    CHECK(s.buttons[2] == kDefaultButtons);
    CHECK(s.folders == std::vector<std::string>{"C:/x"});
    CHECK(parse_settings("") == Settings{});
}

TEST_CASE("a file that is not ours is kept aside") {
    const fs::path path = fs::temp_directory_path() / "ezy_settings_test.txt";
    const fs::path backup = fs::path(path) += ".bak";
    fs::remove(backup);
    std::ofstream(path) << "\x01garbage";
    CHECK(load_settings(path) == Settings{});
    CHECK(fs::exists(backup));
    CHECK_FALSE(fs::exists(path));

    Settings s;
    s.dead_zone = 20;
    s.rumble = false;
    REQUIRE(save_settings(s, path));
    CHECK(load_settings(path) == s);
    fs::remove(path);
    fs::remove(backup);
    CHECK(load_settings(path) == Settings{});
}

TEST_CASE("when a game was played, in words") {
    const std::int64_t now = 1'800'000'000;
    GameRecord game;
    CHECK(played_text(game, now) == "Sin jugar todav\xC3\xAD" "a");
    game.last_played = now;
    CHECK(played_text(game, now) == "Jugado hoy");
    game.seconds = 4800;
    CHECK(played_text(game, now) == "Jugado hoy, 1 h 20 min");
    game.last_played = now - 86400;
    game.seconds = 7200;
    CHECK(played_text(game, now) == "Jugado ayer, 2 h");
    game.last_played = now - 5 * 86400;
    game.seconds = 125;
    CHECK(played_text(game, now) == "Jugado hace 5 d\xC3\xAD" "as, 2 min");
}
