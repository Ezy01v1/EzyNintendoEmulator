#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <map>
#include <thread>

#include "cover_art.hpp"

namespace fs = std::filesystem;
using namespace ezy::frontend;
using Result = FoundCover::Result;

namespace {

const std::string kPicture = "\x89PNG\r\n\x1A\npixels";
const std::string kN64 = "/libretro-thumbnails/Nintendo_-_Nintendo_64/master/Named_Boxarts/";

Download reply(const std::string& body) { return {200, {body.begin(), body.end()}}; }

std::string first(Console console, std::string_view stem) {
    const auto path = cover_paths(console, stem).front();
    return path.substr(path.rfind('/') + 1);
}

struct Folder {
    fs::path path = fs::temp_directory_path() / "ezy_covers_test";
    Folder() { fs::remove_all(path); }
    ~Folder() { fs::remove_all(path); }
};

template <typename Condition>
bool wait_for(Condition condition) {
    for (int i = 0; i < 500; ++i) {
        if (condition()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

}  // namespace

TEST_CASE("cover names come from the file's name") {
    CHECK(first(Console::GameCube, "Super Mario Sunshine (USA).nkit") == "Super Mario Sunshine (USA).png");
    CHECK(first(Console::N64, "Legend of Zelda, The - Ocarina of Time (U) (V1.2) [!]") == "Legend of Zelda, The - Ocarina of Time (USA) (Rev 2).png");
    CHECK(first(Console::N64, "Super Mario 64 (U) (V1.0)") == "Super Mario 64 (USA).png");
    CHECK(first(Console::Gba, "Mario & Luigi (USA)") == "Mario _ Luigi (USA).png");
    const auto paths = cover_paths(Console::N64, "Star Fox 64 (Japan) (Rev 1)");
    REQUIRE(paths.size() > 2);
    CHECK(paths[0] == kN64 + "Star Fox 64 (Japan) (Rev 1).png");
    CHECK(paths[1] == kN64 + "Star Fox 64 (Japan).png");
    CHECK(paths[2] == kN64 + "Star Fox 64 (USA).png");
}

TEST_CASE("a cover that is a link to another is followed") {
    const std::map<std::string, std::string> server = {{kN64 + "Star Fox 64 (USA) (Rev 1).png", "Star Fox 64 (USA).png"},
                                                       {kN64 + "Star Fox 64 (USA).png", kPicture}};
    const auto download = [&](const std::string& path) {
        const auto it = server.find(path);
        return it == server.end() ? Download{404, {}} : reply(it->second);
    };
    const auto found = find_cover(Console::N64, "Star Fox 64 (USA) (Rev 1)", download);
    CHECK(found.result == Result::Found);
    CHECK(found.image.size() == kPicture.size());
    CHECK(find_cover(Console::N64, "Another", download).result == Result::Missing);
}

TEST_CASE("links in a circle, links out of the folder and web pages are not covers") {
    for (const std::string body : {"Loop (USA).png", "../../secret.png", "<html>no</html>", ""}) {
        CAPTURE(body);
        int asked = 0;
        const auto found = find_cover(Console::N64, "Loop (USA)", [&](const std::string& path) {
            ++asked;
            CHECK(path.starts_with(kN64));
            CHECK(path.find("..") == std::string::npos);
            return reply(body);
        });
        CHECK(found.result == Result::Missing);
        CHECK(asked < 30);
    }
}

TEST_CASE("no connection is not the same as no cover") {
    CHECK(find_cover(Console::N64, "A", [](const std::string&) { return Download{}; }).result == Result::Offline);
    CHECK(find_cover(Console::N64, "A", [](const std::string&) { return Download{429, {}}; }).result == Result::Offline);
}

TEST_CASE("the fetcher keeps covers and remembers the games that have none") {
    const Folder folder;
    const Game good{"E:/a/Good (USA).z64", "Good", Console::N64}, bad{"E:/a/Bad 1.2 (USA).z64", "Bad", Console::N64};
    CHECK(cover_file(folder.path, bad).filename() == "Bad 1.2 (USA).png");
    CoverFetcher fetcher(folder.path, [](const std::string& path) {
        return path.find("Good") == std::string::npos ? Download{404, {}} : reply(kPicture);
    });
    fetcher.look_for({good, bad});
    CHECK(wait_for([&] { return cover_known_missing(cover_file(folder.path, bad)); }));
    const auto done = fetcher.take();
    REQUIRE(done.size() == 1);
    CHECK(done[0].path == good.path);
    CHECK(fs::file_size(cover_file(folder.path, good)) == kPicture.size());
    CHECK_FALSE(cover_known_missing(cover_file(folder.path, good)));
    CHECK(fetcher.take().empty());
}

TEST_CASE("without a connection the fetcher gives up and marks nothing") {
    const Folder folder;
    std::atomic<int> asked = 0;
    {
        CoverFetcher fetcher(folder.path, [&](const std::string&) {
            ++asked;
            return Download{};
        });
        fetcher.look_for({{"E:/A.z64", "A", Console::N64}, {"E:/B.z64", "B", Console::N64}});
        CHECK(wait_for([&] { return asked > 0; }));
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    CHECK(asked == 1);
    CHECK_FALSE(fs::exists(folder.path));
}
