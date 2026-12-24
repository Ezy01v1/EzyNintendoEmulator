#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <string>

#include "library.hpp"

namespace fs = std::filesystem;
using namespace ezy::frontend;

namespace {

struct TempFolder {
    fs::path path = fs::temp_directory_path() / "ezy_library_test";
    TempFolder() {
        fs::remove_all(path);
        fs::create_directories(path);
    }
    ~TempFolder() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void write(const fs::path& path, const std::string& data = "x") {
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << data;
}

std::string disc(std::size_t at, const std::string& magic) {
    std::string data(0x440, '\0');
    data.replace(at, magic.size(), magic);
    return data;
}

}  // namespace

TEST_CASE("titles lose the tags of the file name") {
    CHECK(clean_title("Mario Kart 64 (USA)") == "Mario Kart 64");
    CHECK(clean_title("Super Mario Sunshine (USA).nkit") == "Super Mario Sunshine");
    CHECK(clean_title("Mario Kart - Double Dash!! (USA).nkit") == "Mario Kart: Double Dash!!");
    CHECK(clean_title("Pokemon - Silver Version (USA, Europe) (SGB Enhanced) (GB Compatible)") == "Pokemon: Silver Version");
    CHECK(clean_title("Legend of Zelda, The - Ocarina of Time (USA)") == "The Legend of Zelda: Ocarina of Time");
    CHECK(clean_title("Mask, The (USA)") == "The Mask");
    CHECK(clean_title("Tetris [!]") == "Tetris");
    CHECK(clean_title("(USA)") == "(USA)");
    CHECK(clean_title("Spider-Man") == "Spider-Man");
}

TEST_CASE("searching ignores case and accents") {
    CHECK(matches("Pok\xC3\xA9mon Silver", "pokemon s"));
    CHECK(matches("Pokemon Silver", "POK\xC3\x89MON"));
    CHECK(matches("anything", ""));
    CHECK_FALSE(matches("Mario Kart 64", "zelda"));
    CHECK(fold("\xC3\x91\xC3\xB1\xC3\x9C\xC3\xBC") == "nnuu");
}

TEST_CASE("a folder is searched with its subfolders, by what the files are") {
    TempFolder temp;
    write(temp.path / "Mario Kart 64 (USA).z64");
    write(temp.path / "Mario Kart 64 (USA).eep");
    write(temp.path / "Mario Kart 64.zip");
    write(temp.path / "GBA" / "Metroid Fusion (USA).GBA");
    write(temp.path / from_utf8("Pok\xC3\xA9mon.gbc"));
    write(temp.path / "misc" / "deep" / "Sunshine (USA).nkit.iso", disc(0x1C, "\xC2\x33\x9F\x3D"));
    write(temp.path / "misc" / "Sports.iso", disc(0x18, "\x5D\x1C\x9E\xA3"));
    write(temp.path / "misc" / "linux.iso", disc(0, "x"));
    write(temp.path / "misc" / "tiny.iso");

    const auto games = scan(temp.path);
    REQUIRE(games.size() == 5);
    CHECK(games[0].title == "Mario Kart 64");
    CHECK(games[0].console == Console::N64);
    CHECK(games[1].title == "Metroid Fusion");
    CHECK(games[1].console == Console::Gba);
    CHECK(games[2].title == "Pok\xC3\xA9mon");
    CHECK(games[2].console == Console::GameBoy);
    CHECK(fs::exists(from_utf8(to_utf8(games[2].path))));
    CHECK(games[3].title == "Sports");
    CHECK(games[3].console == Console::Wii);
    CHECK(games[4].title == "Sunshine");
    CHECK(games[4].console == Console::GameCube);
}

TEST_CASE("a missing folder has no games") { CHECK(scan("Z:/not/there").empty()); }

TEST_CASE("a scan can be stopped and has a limit") {
    TempFolder temp;
    write(temp.path / "a.gba");
    std::stop_source stop;
    stop.request_stop();
    CHECK(scan(temp.path, stop.get_token()).empty());
    CHECK(scan(temp.path, {}, std::chrono::steady_clock::now()).empty());
    CHECK(scan(temp.path).size() == 1);
}
