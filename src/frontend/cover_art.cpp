#include "cover_art.hpp"

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <winhttp.h>
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <optional>
#include <system_error>

#include "file_util.hpp"

namespace ezy::frontend {

namespace {

constexpr std::array<std::uint8_t, 8> kPng = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};

std::vector<std::string_view> repositories(Console console) {
    switch (console) {
        case Console::GameBoy: return {"Nintendo_-_Game_Boy_Color", "Nintendo_-_Game_Boy"};
        case Console::Gba: return {"Nintendo_-_Game_Boy_Advance"};
        case Console::N64: return {"Nintendo_-_Nintendo_64"};
        case Console::GameCube: return {"Nintendo_-_GameCube"};
        case Console::Wii: return {"Nintendo_-_Wii"};
    }
    return {};
}

// "(U)" and "(V1.2)" are how older sets write "(USA)" and "(Rev 2)".
std::string modern_tag(const std::string& tag) {
    if (tag == "(U)") return "(USA)";
    if (tag == "(E)") return "(Europe)";
    if (tag == "(J)") return "(Japan)";
    if (tag.size() == 6 && tag.starts_with("(V1.") && tag[4] >= '0' && tag[4] <= '9')
        return tag[4] == '0' ? std::string() : std::string("(Rev ") + tag[4] + ')';
    return tag;
}

bool is_region(std::string_view tag) {
    return tag.find("USA") != std::string_view::npos || tag.find("Europe") != std::string_view::npos ||
           tag.find("Japan") != std::string_view::npos || tag.find("World") != std::string_view::npos;
}

struct Name {
    std::string base;
    std::vector<std::string> tags;  // "(USA)", "(Rev 1)"
};

Name read_name(std::string_view stem) {
    if (const auto at = fold(stem).rfind(".nkit"); at != std::string::npos && at + 5 == stem.size()) stem.remove_suffix(5);
    Name name;
    bool tagged = false;
    for (std::size_t i = 0; i < stem.size(); ++i) {
        const char c = stem[i];
        if (c == '(' || c == '[') {
            const auto end = stem.find(c == '(' ? ')' : ']', i);
            if (end == std::string_view::npos) break;
            if (c == '(') {
                if (auto tag = modern_tag(std::string(stem.substr(i, end - i + 1))); !tag.empty()) name.tags.push_back(std::move(tag));
                tagged = true;
            }
            i = end;
        } else if (!tagged) {
            // What the repositories write as an underscore.
            name.base += std::string_view("&*/:`<>?\\|\"").find(c) == std::string_view::npos ? c : '_';
        }
    }
    while (name.base.ends_with(' ')) name.base.pop_back();
    return name;
}

#ifdef _WIN32
constexpr std::size_t kLargest = 8U << 20;

struct CloseInternet {
    void operator()(void* handle) const { WinHttpCloseHandle(handle); }
};
using Internet = std::unique_ptr<void, CloseInternet>;

std::wstring encode(const std::string& path) {
    static constexpr std::string_view kHex = "0123456789ABCDEF";
    std::wstring out;
    for (const char c : path) {
        const auto byte = static_cast<unsigned char>(c);
        const bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                           std::string_view("/-_.~").find(c) != std::string_view::npos;
        if (plain) {
            out += static_cast<wchar_t>(c);
        } else {
            out += L'%';
            out += static_cast<wchar_t>(kHex[byte >> 4]);
            out += static_cast<wchar_t>(kHex[byte & 15]);
        }
    }
    return out;
}

Download get(HINTERNET connection, const std::string& path) {
    const Internet request(WinHttpOpenRequest(connection, L"GET", encode(path).c_str(), nullptr, WINHTTP_NO_REFERER,
                                              WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE | WINHTTP_FLAG_ESCAPE_DISABLE));
    if (!request || !WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.get(), nullptr))
        return {};
    DWORD status = 0, size = sizeof status;
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                             &status, &size, WINHTTP_NO_HEADER_INDEX))
        return {};
    Download out{static_cast<int>(status), {}};
    if (status != 200) return out;
    for (;;) {
        std::array<std::uint8_t, 16384> chunk;
        DWORD read = 0;
        if (!WinHttpReadData(request.get(), chunk.data(), static_cast<DWORD>(chunk.size()), &read)) return {};
        if (read == 0) return out;
        out.body.insert(out.body.end(), chunk.begin(), chunk.begin() + read);
        if (out.body.size() > kLargest) return {404, {}};
    }
}

#endif

std::filesystem::path missing_mark(std::filesystem::path file) { return file += ".none"; }

}  // namespace

#ifdef _WIN32  // on a Mac, cover_download_mac.cpp
Downloader make_downloader() {
    struct State {
        Internet session, connection;  // the connection closes first
    };
    // Connects with the first download, not before.
    return [state = std::make_shared<State>()](const std::string& path) -> Download {
        if (!state->connection) {
            state->session.reset(WinHttpOpen(L"cover-fetcher/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                             WINHTTP_NO_PROXY_BYPASS, 0));
            if (!state->session) return {};
            WinHttpSetTimeouts(state->session.get(), 5000, 5000, 5000, 5000);
            state->connection.reset(WinHttpConnect(state->session.get(), L"raw.githubusercontent.com", INTERNET_DEFAULT_HTTPS_PORT, 0));
            if (!state->connection) return {};
        }
        return get(state->connection.get(), path);
    };
}
#endif

std::vector<std::string> cover_paths(Console console, std::string_view stem) {
    const Name name = read_name(stem);
    std::vector<std::string> names;
    const auto add = [&](std::string text) {
        if (std::ranges::find(names, text) == names.end()) names.push_back(std::move(text));
    };
    std::string whole = name.base;
    for (const auto& tag : name.tags) whole += ' ' + tag;
    add(whole);
    if (const auto region = std::ranges::find_if(name.tags, is_region); region != name.tags.end()) add(name.base + ' ' + *region);
    for (const char* region : {"(USA)", "(USA, Europe)", "(World)", "(Europe)", "(Japan)"}) add(name.base + ' ' + region);

    std::vector<std::string> paths;
    for (const auto& text : names) {
        for (const auto repository : repositories(console))
            paths.push_back("/libretro-thumbnails/" + std::string(repository) + "/master/Named_Boxarts/" + text + ".png");
    }
    return paths;
}

FoundCover find_cover(Console console, std::string_view stem, const Downloader& download) {
    using Result = FoundCover::Result;
    for (std::string path : cover_paths(console, stem)) {
        // A link is a file whose content is the name of another one beside it.
        for (int links = 0; links < 3; ++links) {
            Download got = download(path);
            if (got.status == 404) break;
            if (got.status != 200) return {Result::Offline, {}};  // or the server wants no more for now
            if (got.body.size() > kPng.size() && std::equal(kPng.begin(), kPng.end(), got.body.begin())) return {Result::Found, std::move(got.body)};
            const std::string target(got.body.begin(), got.body.end());
            if (target.size() > 300 || !target.ends_with(".png") || target.find_first_of("/\\\n") != std::string::npos) break;
            path = path.substr(0, path.rfind('/') + 1) + target;
        }
    }
    return {};
}

std::filesystem::path cover_file(const std::filesystem::path& folder, const Game& game) {
    static constexpr std::array<const char*, kConsoles> kFolders = {"gb", "gba", "n64", "gamecube", "wii"};
    auto file = folder / kFolders[static_cast<std::size_t>(game.console)] / game.path.stem();
    return file += ".png";
}

bool cover_known_missing(const std::filesystem::path& file) {
    std::error_code ec;
    const auto time = std::filesystem::last_write_time(missing_mark(file), ec);
    return !ec && std::filesystem::file_time_type::clock::now() - time < std::chrono::days(7);
}

CoverFetcher::CoverFetcher(std::filesystem::path folder, Downloader download)
    : folder_(std::move(folder)), download_(std::move(download)), thread_([this](std::stop_token stop) { run(stop); }) {}

void CoverFetcher::look_for(std::vector<Game> games) {
    std::ranges::reverse(games);  // taken from the end
    {
        const std::lock_guard lock(mutex_);
        queue_ = std::move(games);
    }
    wake_.notify_one();
}

std::vector<Game> CoverFetcher::take() {
    const std::lock_guard lock(mutex_);
    return std::exchange(done_, {});
}

void CoverFetcher::run(std::stop_token stop) {
    for (;;) {
        std::optional<Game> game;
        {
            std::unique_lock lock(mutex_);
            if (!wake_.wait(lock, stop, [this] { return !queue_.empty(); })) return;
            game = std::move(queue_.back());
            queue_.pop_back();
        }
        const auto file = cover_file(folder_, *game);
        std::error_code ec;
        bool have = std::filesystem::exists(file, ec);  // from the same game in another folder
        if (!have) {
            const auto found = find_cover(game->console, to_utf8(game->path.stem()), [&](const std::string& path) {
                return stop.stop_requested() ? Download{} : download_(path);
            });
            if (stop.stop_requested()) return;
            if (found.result == FoundCover::Result::Offline) {
                const std::lock_guard lock(mutex_);
                queue_.clear();
                continue;
            }
            std::filesystem::create_directories(file.parent_path(), ec);
            have = found.result == FoundCover::Result::Found;
            if (have) have = write_file_atomically(file, found.image);
            else write_file_atomically(missing_mark(file), {});
        }
        if (!have) continue;
        const std::lock_guard lock(mutex_);
        done_.push_back(std::move(*game));
    }
}

}  // namespace ezy::frontend
