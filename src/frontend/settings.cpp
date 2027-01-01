#include "settings.hpp"

#include <algorithm>
#include <charconv>
#include <ctime>
#include <fstream>
#include <iterator>
#include <system_error>

#include "file_util.hpp"

namespace ezy::frontend {

namespace {

constexpr std::string_view kHeader = "# EzyNintendo settings";

template <typename T>
void read_number(std::string_view text, T& value, T low, T high) {
    T parsed{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), parsed);
    if (error == std::errc{} && end == text.data() + text.size()) value = std::clamp(parsed, low, high);
}

void read_bool(std::string_view text, bool& value) {
    if (text == "1") value = true;
    if (text == "0") value = false;
}

bool read_image(std::string_view key, std::string_view value, ImageSettings& image) {
    if (key == "gc_scale") read_number(value, image.gc_scale, 1, 4);
    else if (key == "gc_anisotropic") read_bool(value, image.gc_anisotropic);
    else if (key == "gc_textures") read_bool(value, image.gc_textures);
    else if (key == "wii_pad") read_number(value, image.wii_pad, 0, 4);
    else if (key == "wii_wide") read_bool(value, image.wii_wide);
    else if (key == "n64_filter") read_bool(value, image.n64_filter);
    else if (key == "gb_colors") read_bool(value, image.gb_colors);
    else if (key == "n64_fast") read_bool(value, image.n64_fast);
    else return false;
    return true;
}

void write_image(std::string& out, const ImageSettings& image) {
    out += "gc_scale=" + std::to_string(image.gc_scale) + '\n';
    out += "gc_anisotropic=" + std::to_string(image.gc_anisotropic) + '\n';
    out += "gc_textures=" + std::to_string(image.gc_textures) + '\n';
    out += "wii_pad=" + std::to_string(image.wii_pad) + '\n';
    out += "wii_wide=" + std::to_string(image.wii_wide) + '\n';
    out += "n64_filter=" + std::to_string(image.n64_filter) + '\n';
    out += "gb_colors=" + std::to_string(image.gb_colors) + '\n';
    out += "n64_fast=" + std::to_string(image.n64_fast) + '\n';
}

// "0,1,2,...": only a permutation is accepted.
void read_buttons(std::string_view text, ButtonMap& map) {
    ButtonMap read{};
    std::array<bool, kAssignable> used{};
    for (std::size_t i = 0; i < kAssignable; ++i) {
        const std::size_t at = 2 * i;
        if (text.size() != 2 * kAssignable - 1 || (i > 0 && text[at - 1] != ',')) return;
        const int button = text[at] - '0';
        if (button < 0 || button >= static_cast<int>(kAssignable) || used[static_cast<std::size_t>(button)]) return;
        used[static_cast<std::size_t>(button)] = true;
        read[i] = static_cast<PadButton>(button);
    }
    map = read;
}

}  // namespace

Settings parse_settings(std::string_view text) {
    Settings settings;
    GameRecord* game = nullptr;  // after a "[game]" line
    while (!text.empty()) {
        const auto end = std::min(text.find('\n'), text.size());
        std::string_view line = text.substr(0, end);
        text.remove_prefix(std::min(end + 1, text.size()));
        if (line.ends_with('\r')) line.remove_suffix(1);
        const auto equals = line.find('=');
        if (line.starts_with('#') || equals == std::string_view::npos) continue;
        const std::string_view key = line.substr(0, equals), value = line.substr(equals + 1);
        if (key == "game") {
            game = value.empty() ? nullptr : &settings.games[std::string(value)];
        } else if (game) {
            if (key == "last_played") read_number<std::int64_t>(value, game->last_played, 0, INT64_MAX);
            else if (key == "seconds") read_number<std::int64_t>(value, game->seconds, 0, INT64_MAX);
            else if (key == "favorite") read_bool(value, game->favorite);
            else if (key == "hidden") read_bool(value, game->hidden);
            else if (key == "cover") game->cover = value;
            else if (ImageSettings image = game->image.value_or(settings.image); read_image(key, value, image)) game->image = image;
        } else if (key == "folder") {
            if (!value.empty() && std::ranges::find(settings.folders, value) == settings.folders.end()) settings.folders.emplace_back(value);
        } else if (key == "game_volume") {
            read_number(value, settings.game_volume, 0, 100);
        } else if (key == "menu_volume") {
            read_number(value, settings.menu_volume, 0, 100);
        } else if (key == "mute") {
            read_bool(value, settings.mute);
        } else if (key == "dead_zone") {
            read_number(value, settings.dead_zone, 0, 50);
        } else if (key == "rumble") {
            read_bool(value, settings.rumble);
        } else if (key == "animations") {
            read_bool(value, settings.animations);
        } else if (key == "show_speed") {
            read_bool(value, settings.show_speed);
        } else if (key == "covers_online") {
            read_bool(value, settings.covers_online);
        } else if (key == "full_screen") {
            read_bool(value, settings.full_screen);
        } else if (key.starts_with("buttons")) {
            int console = -1;
            read_number(key.substr(7), console, -1, kConsoles - 1);
            if (console >= 0) read_buttons(value, settings.buttons[static_cast<std::size_t>(console)]);
        } else {
            read_image(key, value, settings.image);
        }
    }
    return settings;
}

std::string format_settings(const Settings& settings) {
    std::string out(kHeader);
    out += '\n';
    for (const auto& folder : settings.folders) out += "folder=" + folder + '\n';
    write_image(out, settings.image);
    out += "game_volume=" + std::to_string(settings.game_volume) + '\n';
    out += "menu_volume=" + std::to_string(settings.menu_volume) + '\n';
    out += "mute=" + std::to_string(settings.mute) + '\n';
    out += "dead_zone=" + std::to_string(settings.dead_zone) + '\n';
    out += "rumble=" + std::to_string(settings.rumble) + '\n';
    out += "animations=" + std::to_string(settings.animations) + '\n';
    out += "show_speed=" + std::to_string(settings.show_speed) + '\n';
    out += "covers_online=" + std::to_string(settings.covers_online) + '\n';
    out += "full_screen=" + std::to_string(settings.full_screen) + '\n';
    for (std::size_t console = 0; console < settings.buttons.size(); ++console) {
        out += "buttons" + std::to_string(console) + '=';
        for (std::size_t i = 0; i < kAssignable; ++i) {
            if (i > 0) out += ',';
            out += static_cast<char>('0' + static_cast<int>(settings.buttons[console][i]));
        }
        out += '\n';
    }
    // The games go last: every line after a "game=" belongs to it.
    for (const auto& [path, game] : settings.games) {
        if (game == GameRecord{}) continue;
        out += "game=" + path + '\n';
        out += "last_played=" + std::to_string(game.last_played) + '\n';
        out += "seconds=" + std::to_string(game.seconds) + '\n';
        out += "favorite=" + std::to_string(game.favorite) + '\n';
        out += "hidden=" + std::to_string(game.hidden) + '\n';
        if (!game.cover.empty()) out += "cover=" + game.cover + '\n';
        if (game.image) write_image(out, *game.image);
    }
    return out;
}

namespace {

std::tm local_time(std::int64_t seconds) {
    const auto time = static_cast<std::time_t>(seconds);
    std::tm out{};
    localtime_s(&out, &time);
    return out;
}

// Days since a fixed one, by the calendar on the wall.
std::int64_t local_day(std::int64_t seconds) {
    std::tm day = local_time(seconds);
    day.tm_hour = 12;  // away from any change of hour
    day.tm_min = day.tm_sec = 0;
    return static_cast<std::int64_t>(std::mktime(&day)) / 86400;
}

std::string day_and_month(const std::tm& t) {
    static constexpr std::array<const char*, 12> kMonths = {"ene", "feb", "mar", "abr", "may", "jun",
                                                            "jul", "ago", "sep", "oct", "nov", "dic"};
    return std::to_string(t.tm_mday) + ' ' + kMonths[static_cast<std::size_t>(t.tm_mon)];
}

}  // namespace

std::string date_text(std::int64_t unix_seconds) {
    const std::tm t = local_time(unix_seconds);
    std::array<char, 16> clock{};
    std::strftime(clock.data(), clock.size(), ", %H:%M", &t);
    return day_and_month(t) + clock.data();
}

std::string played_text(const GameRecord& record, std::int64_t now) {
    if (record.last_played == 0) return "Sin jugar todav\xC3\xAD" "a";
    std::string out = "Jugado ";
    const std::int64_t days = local_day(now) - local_day(record.last_played);
    if (days <= 0) out += "hoy";
    else if (days == 1) out += "ayer";
    else if (days < 30) out += "hace " + std::to_string(days) + " d\xC3\xAD" "as";
    else out += "el " + day_and_month(local_time(record.last_played));
    const std::int64_t minutes = record.seconds / 60;
    if (minutes >= 60) out += ", " + std::to_string(minutes / 60) + " h";
    if (minutes >= 60 && minutes % 60) out += ' ' + std::to_string(minutes % 60) + " min";
    if (minutes > 0 && minutes < 60) out += ", " + std::to_string(minutes) + " min";
    return out;
}

Settings load_settings(const std::filesystem::path& path) {
    std::string text;
    {
        std::ifstream file(path, std::ios::binary);
        if (!file) return {};
        text.assign(std::istreambuf_iterator<char>(file), {});
    }
    if (!text.starts_with(kHeader)) {
        std::filesystem::path backup = path;
        backup += ".bak";
        std::error_code ec;
        std::filesystem::rename(path, backup, ec);
        return {};
    }
    return parse_settings(text);
}

bool save_settings(const Settings& settings, const std::filesystem::path& path) {
    const std::string text = format_settings(settings);
    return write_file_atomically(path, {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
}

}  // namespace ezy::frontend
