#include "library.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <system_error>
#include <utility>

namespace ezy::frontend {

namespace {

std::string lower_extension(const std::filesystem::path& path) {
    std::string ext = to_utf8(path.extension());
    std::ranges::transform(ext, ext.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
    return ext;
}

std::optional<Console> disc_console(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    std::array<char, 0x20> header{};
    if (!file.read(header.data(), header.size())) return std::nullopt;
    if (std::string_view(header.data(), 4) == "WBFS") return Console::Wii;
    const auto word = [&](std::size_t at) {
        std::uint32_t value = 0;
        for (std::size_t i = 0; i < 4; ++i) value = value << 8 | static_cast<std::uint8_t>(header[at + i]);
        return value;
    };
    if (word(0x18) == 0x5D1C9EA3) return Console::Wii;
    if (word(0x1C) == 0xC2339F3D) return Console::GameCube;
    return std::nullopt;
}

void trim(std::string& text) {
    while (!text.empty() && text.back() == ' ') text.pop_back();
    text.erase(0, std::min(text.find_first_not_of(' '), text.size()));
}

}  // namespace

std::string to_utf8(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return {text.begin(), text.end()};
}

std::filesystem::path from_utf8(std::string_view text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

std::string_view console_name(Console console) {
    switch (console) {
        case Console::GameBoy: return "GB / GBC";
        case Console::Gba: return "GBA";
        case Console::N64: return "N64";
        case Console::GameCube: return "GameCube";
        case Console::Wii: return "Wii";
    }
    return "";
}

std::optional<Console> console_of(const std::filesystem::path& path) {
    const std::string ext = lower_extension(path);
    if (ext == ".gb" || ext == ".gbc") return Console::GameBoy;
    if (ext == ".gba") return Console::Gba;
    if (ext == ".z64" || ext == ".v64" || ext == ".n64") return Console::N64;
    if (ext == ".iso" || ext == ".gcm" || ext == ".wbfs") return disc_console(path);
    return std::nullopt;
}

std::string clean_title(std::string_view stem) {
    std::string title(stem);
    if (const auto at = fold(title).rfind(".nkit"); at != std::string::npos && at + 5 == title.size()) title.resize(at);
    // "(USA)", "(Rev 1)", "[!]": everything in brackets.
    std::string out;
    int depth = 0;
    for (const char c : title) {
        if (c == '(' || c == '[') ++depth;
        else if ((c == ')' || c == ']') && depth > 0) --depth;
        else if (depth == 0) out += c;
    }
    trim(out);
    if (out.empty()) return std::string(stem);  // nothing but tags
    // File names cannot have a colon; " - " stands for it.
    if (const auto dash = out.find(" - "); dash != std::string::npos && dash > 0) out.replace(dash, 3, ": ");
    // "Legend of Zelda, The: Ocarina of Time", as lists sort it.
    if (const auto the = out.find(", The"); the != std::string::npos && (the + 5 == out.size() || out[the + 5] == ':')) {
        out.erase(the, 5);
        out.insert(0, "The ");
    }
    return out;
}

std::string fold(std::string_view utf8) {
    // The accented letters of Latin-1 (C3 80 to C3 BF) by their second byte.
    static constexpr std::string_view kLatin = "aaaaaaaceeeeiiiidnooooo ouuuuypsaaaaaaaceeeeiiiidnooooo ouuuuypy";
    std::string out;
    for (std::size_t i = 0; i < utf8.size(); ++i) {
        const auto c = static_cast<unsigned char>(utf8[i]);
        if (c == 0xC3 && i + 1 < utf8.size() && (static_cast<unsigned char>(utf8[i + 1]) & 0xC0) == 0x80) {
            out += kLatin[static_cast<unsigned char>(utf8[++i]) & 0x3F];
        } else {
            out += c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : static_cast<char>(c);
        }
    }
    return out;
}

bool matches(std::string_view title, std::string_view query) {
    return fold(title).find(fold(query)) != std::string::npos;
}

std::vector<Game> scan(const std::filesystem::path& folder, std::stop_token stop, Deadline deadline) {
    std::vector<Game> games;
    std::error_code ec;
    std::filesystem::recursive_directory_iterator it(folder, std::filesystem::directory_options::skip_permission_denied, ec);
    for (const std::filesystem::recursive_directory_iterator end; !ec && it != end && !stop.stop_requested(); it.increment(ec)) {
        if (std::chrono::steady_clock::now() >= deadline) break;
        std::error_code file_ec;
        if (!it->is_regular_file(file_ec) || file_ec) continue;
        if (const auto console = console_of(it->path()))
            games.push_back({it->path(), clean_title(to_utf8(it->path().stem())), *console});
    }
    std::ranges::sort(games, [](const Game& a, const Game& b) {
        return std::pair(fold(a.title), a.path) < std::pair(fold(b.title), b.path);
    });
    return games;
}

}  // namespace ezy::frontend
