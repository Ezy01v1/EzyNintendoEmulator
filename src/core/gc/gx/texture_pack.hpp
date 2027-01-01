#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "gc/gx/texture_decode.hpp"

namespace ezy::gc::gx {

// A picture of a texture pack as the GPU takes it: every level, one after another.
struct PackPicture {
    enum class Format : std::uint8_t { Rgba8, Bc1, Bc2, Bc3, Bc7 };
    Format format = Format::Rgba8;
    int width = 0, height = 0;
    unsigned levels = 1;
    std::vector<std::uint8_t> bytes;

    // Of one level: bytes in a row (of texels, or of 4x4 blocks) and rows.
    struct Layout {
        std::size_t pitch = 0, rows = 0;
        [[nodiscard]] std::size_t size() const { return pitch * rows; }
    };
    [[nodiscard]] Layout layout(unsigned level) const;
};

// The picture in a .dds file, or nothing if it is damaged or of a kind the packs do not use.
[[nodiscard]] std::optional<PackPicture> read_dds(std::span<const std::uint8_t> file);
// Gives an Rgba8 picture of one level all its smaller ones.
void add_levels(PackPicture& picture);

// What tells one texture of a game from another in the names of a pack: "tex1_<width>x<height>[_m]_
// <hash of its bytes>[_<hash of the part of the palette it uses>]_<format>".
struct TextureName {
    std::string base, texture, palette, format;
    [[nodiscard]] std::string full() const { return base + '_' + texture + palette + '_' + format; }
};
// `image`: the bytes of the largest level. `palette` in host order. `mipmapped`: the texture's
// filter uses smaller levels, whether it has them or not.
[[nodiscard]] TextureName texture_name(TextureFormat format, int width, int height, bool mipmapped,
                                       std::span<const std::uint8_t> image, std::span<const std::uint16_t> palette);

// A folder with pictures to draw with instead of the game's textures, in the format of the packs
// made for Dolphin (.png and .dds, in any folder inside it). They are read by threads of their
// own: the game draws with its texture until they come. With more pictures than fit in `budget`
// bytes, the ones asked for too late are left out until others are no longer drawn.
class TexturePack {
public:
    // What the backend makes of a picture, on one of those threads.
    using Made = std::shared_ptr<void>;
    using Make = std::function<Made(const PackPicture&)>;
    // Reads a .png as Rgba8; nothing if it cannot.
    using ReadPng = std::function<std::optional<PackPicture>(const std::filesystem::path&)>;

    // The folder of a game in the one with all of them: its whole ID or the first three letters,
    // which a pack for every region has; or one that holds a file with either name and .txt, as
    // Dolphin takes them. Empty if there is none.
    [[nodiscard]] static std::filesystem::path folder_of(const std::filesystem::path& all, const std::string& game_id);
    // nullptr if there is no picture in the folder.
    [[nodiscard]] static std::unique_ptr<TexturePack> open(const std::filesystem::path& folder, Make make, ReadPng read_png,
                                                           std::size_t budget = std::size_t{1} << 30);
    ~TexturePack();
    TexturePack(const TexturePack&) = delete;
    TexturePack& operator=(const TexturePack&) = delete;

    [[nodiscard]] std::size_t size() const { return pictures_.size(); }

    static constexpr std::uint32_t kNone = ~0u;
    // The picture for a texture, by its own name or by one with "$" for the palette's hash or for
    // the texture's. kNone: the pack has none.
    [[nodiscard]] std::uint32_t find(const TextureName& name) const;
    enum class State : std::uint8_t { Waiting, Ready, Failed };
    // The first call for a picture asks for it. Whoever draws with it keeps `made`.
    State get(std::uint32_t picture, Made& made);
    // Changes whenever a picture that was asked for is ready or has failed.
    [[nodiscard]] std::uint32_t changes() const { return changes_.load(std::memory_order_acquire); }

    struct Counters {
        std::uint64_t loaded = 0, failed = 0, bytes = 0;  // bytes: those of the ones there are now
    };
    [[nodiscard]] Counters counters() const;

private:
    struct Picture {
        std::filesystem::path path;
        State state = State::Waiting;
        bool asked = false;
        std::size_t bytes = 0;
        std::weak_ptr<void> made;
        std::chrono::steady_clock::time_point last_asked;
    };
    TexturePack(Make make, ReadPng read_png, std::size_t budget)
        : make_(std::move(make)), read_png_(std::move(read_png)), budget_(budget) {}
    [[nodiscard]] std::size_t bytes() const;
    bool make_room();  // false: everything there is is being drawn
    void serve();
    [[nodiscard]] std::optional<PackPicture> read(const std::filesystem::path& path) const;

    Make make_;
    ReadPng read_png_;
    std::size_t budget_;
    std::unordered_map<std::string, std::uint32_t> by_name_;
    mutable std::mutex mutex_;  // of what follows
    std::condition_variable wanted_changed_;
    std::vector<Picture> pictures_;
    std::vector<std::uint32_t> wanted_;     // the last one asked for is read first: it is on the screen
    std::list<std::pair<std::uint32_t, Made>> recent_;  // the last ones used, kept though nothing draws them
    Counters counters_;
    std::chrono::steady_clock::time_point last_left_out_;
    bool stop_ = false;
    std::atomic<std::uint32_t> changes_{0};
    std::vector<std::thread> threads_;
};

}  // namespace ezy::gc::gx
