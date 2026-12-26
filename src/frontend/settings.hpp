#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "library.hpp"
#include "ui_input.hpp"

namespace ezy::frontend {

// What a game reads when it is opened.
struct ImageSettings {
    int gc_scale = 3;            // 1 to 4 times the GameCube's resolution
    bool gc_anisotropic = true;  // sharper textures
    bool gc_textures = true;     // the texture packs in the user's folder, if there is one for the game
    int wii_pad = 0;             // a WiiPad
    bool wii_wide = true;        // Wii games fill a 16:9 screen
    bool n64_filter = true;      // the VI's filtered output
    bool gb_colors = true;       // Game Boy Color's own colours
    bool n64_fast = false;       // Mario Kart 64's graphics in C++, still experimental (--gfx-hle)
    bool operator==(const ImageSettings&) const = default;
};

struct GameRecord {
    std::int64_t last_played = 0;  // Unix seconds, 0 = never
    std::int64_t seconds = 0;      // played in all
    bool favorite = false, hidden = false;
    std::string cover;                   // UTF-8 path of the chosen image, empty = none
    std::optional<ImageSettings> image;  // its own settings instead of the general ones
    bool operator==(const GameRecord&) const = default;
};

struct Settings {
    std::vector<std::string> folders;  // UTF-8
    ImageSettings image;
    int game_volume = 80, menu_volume = 50;  // percent
    bool mute = false;
    int dead_zone = 15;  // percent
    bool rumble = true;
    bool covers_online = true;  // looks for the covers that are missing
    bool animations = true, show_speed = false, full_screen = true;
    std::array<ButtonMap, kConsoles> buttons{kDefaultButtons, kDefaultButtons, kDefaultButtons, kDefaultButtons, kDefaultButtons};
    std::map<std::string, GameRecord> games;  // by the game's path in UTF-8
    bool operator==(const Settings&) const = default;
};

// "key=value" lines. Unknown keys are ignored and bad values keep the default, so that a file
// from another version still opens.
[[nodiscard]] Settings parse_settings(std::string_view text);
[[nodiscard]] std::string format_settings(const Settings& settings);

// "Jugado hoy, 1 h 20 min". `now` in Unix seconds; days are the user's.
[[nodiscard]] std::string played_text(const GameRecord& record, std::int64_t now);
// "24 dic, 20:45".
[[nodiscard]] std::string date_text(std::int64_t unix_seconds);

// A missing file gives the defaults; one that is not ours is renamed to .bak first.
[[nodiscard]] Settings load_settings(const std::filesystem::path& path);
bool save_settings(const Settings& settings, const std::filesystem::path& path);

}  // namespace ezy::frontend
