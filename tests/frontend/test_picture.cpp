#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <vector>

#include "picture.hpp"

namespace fs = std::filesystem;
using namespace ezy::frontend;

TEST_CASE("a picture is written and read back the same") {
    const fs::path path = fs::temp_directory_path() / u8"ezy_im\u00E1gen.png";
    const std::vector<std::uint32_t> pixels = {0xFFFF0000, 0xFF00FF00, 0xFF0000FF, 0xFF123456, 0xFFFFFFFF, 0xFF000000};
    REQUIRE(write_png(path, 3, 2, pixels));
    REQUIRE(write_png(path, 3, 2, pixels));  // over the old one
    const auto read = read_picture(path);
    REQUIRE(read);
    CHECK(read->width == 3);
    CHECK(read->height == 2);
    CHECK(read->argb == pixels);
    fs::remove(path);
}

TEST_CASE("a large picture is shrunk and keeps its shape") {
    const fs::path path = fs::temp_directory_path() / "ezy_large.png";
    REQUIRE(write_png(path, 400, 200, std::vector<std::uint32_t>(80000, 0xFF808080)));
    const auto read = read_picture(path, 100);
    REQUIRE(read);
    CHECK(read->width == 100);
    CHECK(read->height == 50);
    fs::remove(path);
}

TEST_CASE("what is not a picture gives nothing") {
    const fs::path path = fs::temp_directory_path() / "ezy_text.png";
    std::ofstream(path) << "not a picture";
    CHECK_FALSE(read_picture(path));
    fs::remove(path);
    CHECK_FALSE(read_picture(path));
    CHECK_FALSE(write_png(path, 2, 2, std::vector<std::uint32_t>(3)));
}
