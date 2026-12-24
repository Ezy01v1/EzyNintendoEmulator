#pragma once

#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "library.hpp"

// The games' real boxes, from the public libretro-thumbnails repositories. No window, no SDL.
namespace ezy::frontend {

struct Download {
    int status = 0;  // of HTTP; 0 = no connection
    std::vector<std::uint8_t> body;
};
// Takes a path of the server, not yet percent-encoded.
using Downloader = std::function<Download(const std::string& path)>;
[[nodiscard]] Downloader make_downloader();

// The paths to try for a game, best first, from its file name without the extension.
[[nodiscard]] std::vector<std::string> cover_paths(Console console, std::string_view stem);

struct FoundCover {
    enum class Result { Found, Missing, Offline } result = Result::Missing;
    std::vector<std::uint8_t> image;
};
[[nodiscard]] FoundCover find_cover(Console console, std::string_view stem, const Downloader& download);

// Where a game's cover is kept.
[[nodiscard]] std::filesystem::path cover_file(const std::filesystem::path& folder, const Game& game);
// It was looked for in the last week and there was none.
[[nodiscard]] bool cover_known_missing(const std::filesystem::path& file);

// Looks for covers on a thread of its own.
class CoverFetcher {
public:
    explicit CoverFetcher(std::filesystem::path folder, Downloader download = make_downloader());

    // Instead of what was still to be looked for. Without a connection the rest is given up.
    void look_for(std::vector<Game> games);
    // The games whose cover has arrived since the last call.
    [[nodiscard]] std::vector<Game> take();

private:
    void run(std::stop_token stop);

    std::filesystem::path folder_;
    Downloader download_;
    std::mutex mutex_;
    std::condition_variable_any wake_;
    std::vector<Game> queue_, done_;
    std::jthread thread_;  // last, so that it stops before the rest goes away
};

}  // namespace ezy::frontend
