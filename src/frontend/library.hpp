#pragma once

#include <chrono>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

// The game library: which files are games, of which console, and how they are called.
// No window, no SDL.
namespace ezy::frontend {

enum class Console { GameBoy, Gba, N64, GameCube, Wii };
inline constexpr int kConsoles = 5;

struct Game {
    std::filesystem::path path;
    std::string title;  // UTF-8
    Console console = Console::GameBoy;
};

// Settings, titles and ImGui use UTF-8; std::filesystem on Windows does not.
[[nodiscard]] std::string to_utf8(const std::filesystem::path& path);
[[nodiscard]] std::filesystem::path from_utf8(std::string_view text);

[[nodiscard]] std::string_view console_name(Console console);
// Both are the same machine to the emulator.
[[nodiscard]] constexpr bool plays_discs(Console console) { return console == Console::GameCube || console == Console::Wii; }

// The console a file is for, from its extension and, for discs, their magic number (the .iso
// of a GameCube and of a Wii look the same from outside). Empty if it is not a game.
[[nodiscard]] std::optional<Console> console_of(const std::filesystem::path& path);

// "Mario Kart - Double Dash!! (USA).nkit" -> "Mario Kart: Double Dash!!".
[[nodiscard]] std::string clean_title(std::string_view stem);

// Lower case and without accents, to search and sort.
[[nodiscard]] std::string fold(std::string_view utf8);
[[nodiscard]] bool matches(std::string_view title, std::string_view query);

// Every game in the folder and its subfolders, sorted by title. Unreadable folders are
// skipped; one that does not exist has no games. Stopped, or at the deadline, it gives what was
// found so far.
using Deadline = std::chrono::steady_clock::time_point;
[[nodiscard]] std::vector<Game> scan(const std::filesystem::path& folder, std::stop_token stop = {}, Deadline deadline = Deadline::max());

}  // namespace ezy::frontend
