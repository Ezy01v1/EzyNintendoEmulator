#include "gc/gx/texture_pack.hpp"

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <system_error>

#include "gc/gx/xxh64.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace ezy::gc::gx {
namespace {

constexpr int kLargest = 16384;                              // of a Direct3D 11 texture
constexpr std::size_t kLongestFile = 512u * 1024 * 1024;

std::string hex(std::uint64_t value) {
    char text[17];
    std::snprintf(text, sizeof text, "%016llx", static_cast<unsigned long long>(value));
    return text;
}

std::uint32_t read32(std::span<const std::uint8_t> file, std::size_t at) {
    return file[at] | std::uint32_t{file[at + 1]} << 8 | std::uint32_t{file[at + 2]} << 16 | std::uint32_t{file[at + 3]} << 24;
}

std::string lower(std::string text) {
    for (char& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

}  // namespace

PackPicture::Layout PackPicture::layout(unsigned level) const {
    const auto w = static_cast<std::size_t>(std::max(1, width >> level)), h = static_cast<std::size_t>(std::max(1, height >> level));
    if (format == Format::Rgba8) return {w * 4, h};
    return {(w + 3) / 4 * (format == Format::Bc1 ? 8u : 16u), (h + 3) / 4};
}

std::optional<PackPicture> read_dds(std::span<const std::uint8_t> file) {
    constexpr std::size_t kHeader = 128, kHeader10 = 20;
    if (file.size() < kHeader || std::memcmp(file.data(), "DDS ", 4) != 0 || read32(file, 4) != 124 || read32(file, 76) != 32) return {};
    PackPicture p;
    const auto height = read32(file, 12), width = read32(file, 16), levels = std::max(1u, read32(file, 28));
    if (width == 0 || height == 0 || width > kLargest || height > kLargest) return {};
    p.width = static_cast<int>(width);
    p.height = static_cast<int>(height);
    p.levels = std::min(levels, static_cast<unsigned>(std::bit_width(std::max(width, height))));
    auto at = kHeader;
    bool swap = false;  // blue first
    const auto flags = read32(file, 80);
    if (flags & 4) {  // a four-letter code
        const std::string code(reinterpret_cast<const char*>(file.data()) + 84, 4);
        if (code == "DXT1") p.format = PackPicture::Format::Bc1;
        else if (code == "DXT3") p.format = PackPicture::Format::Bc2;
        else if (code == "DXT5") p.format = PackPicture::Format::Bc3;
        else if (code == "DX10" && file.size() >= kHeader + kHeader10) {
            at += kHeader10;
            switch (read32(file, kHeader)) {  // DXGI_FORMAT, plain or sRGB: the console knows of neither
            case 71: case 72: p.format = PackPicture::Format::Bc1; break;
            case 74: case 75: p.format = PackPicture::Format::Bc2; break;
            case 77: case 78: p.format = PackPicture::Format::Bc3; break;
            case 98: case 99: p.format = PackPicture::Format::Bc7; break;
            case 28: case 29: break;
            case 87: case 91: swap = true; break;
            default: return {};
            }
        } else {
            return {};
        }
    } else if ((flags & 0x40) && read32(file, 88) == 32 && read32(file, 96) == 0xFF00) {
        if (read32(file, 92) == 0xFF0000 && read32(file, 100) == 0xFF) swap = true;
        else if (read32(file, 92) != 0xFF || read32(file, 100) != 0xFF0000) return {};
    } else {
        return {};
    }
    if (p.format != PackPicture::Format::Rgba8 && ((p.width | p.height) & 3)) return {};
    std::size_t size = 0;
    for (unsigned level = 0; level < p.levels; ++level) size += p.layout(level).size();
    if (file.size() - at < size) return {};
    p.bytes.assign(file.begin() + static_cast<std::ptrdiff_t>(at), file.begin() + static_cast<std::ptrdiff_t>(at + size));
    const bool opaque = p.format == PackPicture::Format::Rgba8 && at == kHeader && !(flags & 1);
    if (swap || opaque) {
        for (std::size_t i = 0; i < p.bytes.size(); i += 4) {
            if (swap) std::swap(p.bytes[i], p.bytes[i + 2]);
            if (opaque) p.bytes[i + 3] = 255;
        }
    }
    return p;
}

void add_levels(PackPicture& p) {
    if (p.format != PackPicture::Format::Rgba8 || p.levels != 1) return;
    p.levels = static_cast<unsigned>(std::bit_width(static_cast<unsigned>(std::max(p.width, p.height))));
    std::size_t total = 0;
    for (unsigned level = 0; level < p.levels; ++level) total += p.layout(level).size();
    p.bytes.resize(total);
    auto* from = p.bytes.data();
    for (unsigned level = 1; level < p.levels; ++level) {
        const auto above = p.layout(level - 1), here = p.layout(level);
        auto* to = from + above.size();
        const auto w = here.pitch / 4, last_x = above.pitch / 4 - 1, last_y = above.rows - 1;
        for (std::size_t y = 0; y < here.rows; ++y) {
            const auto* row0 = from + std::min(2 * y, last_y) * above.pitch;
            const auto* row1 = from + std::min(2 * y + 1, last_y) * above.pitch;
            for (std::size_t x = 0; x < w; ++x) {
                const auto x0 = std::min(2 * x, last_x) * 4, x1 = std::min(2 * x + 1, last_x) * 4;
                // The colours weigh as much as they are seen, or what is behind a cut-out would
                // come out around it.
                const unsigned a0 = row0[x0 + 3], a1 = row0[x1 + 3], a2 = row1[x0 + 3], a3 = row1[x1 + 3], a = a0 + a1 + a2 + a3;
                auto* out = to + y * here.pitch + 4 * x;
                for (std::size_t c = 0; c < 3; ++c)
                    out[c] = static_cast<std::uint8_t>(a ? (row0[x0 + c] * a0 + row0[x1 + c] * a1 + row1[x0 + c] * a2 + row1[x1 + c] * a3 + a / 2) / a
                                                         : (row0[x0 + c] + row0[x1 + c] + row1[x0 + c] + row1[x1 + c] + 2u) / 4);
                out[3] = static_cast<std::uint8_t>((a + 2) / 4);
            }
        }
        from = to;
    }
}

TextureName texture_name(TextureFormat format, int width, int height, bool mipmapped, std::span<const std::uint8_t> image,
                         std::span<const std::uint16_t> palette) {
    TextureName name{"tex1_" + std::to_string(width) + 'x' + std::to_string(height) + (mipmapped ? "_m" : ""), hex(xxh64(image)), {},
                     std::to_string(static_cast<int>(format))};
    if (palette.empty() || image.empty()) return name;
    // Only the entries between the first and the last one in use count.
    unsigned low = 0xFFFF, high = 0;
    const auto use = [&](unsigned index) { low = std::min(low, index), high = std::max(high, index); };
    if (format == TextureFormat::C4) {
        for (const auto two : image) use(two & 15u), use(two >> 4u);
    } else if (format == TextureFormat::C8) {
        for (const auto one : image) use(one);
    } else {  // Dolphin looks at the first byte of each index only
        for (std::size_t i = 0; i < image.size(); i += 2) use((image[i] & 0x3Fu) << 8);
    }
    std::vector<std::uint8_t> entries;
    for (auto i = low; i <= high && i < palette.size(); ++i) {
        entries.push_back(static_cast<std::uint8_t>(palette[i] >> 8));  // as in the console's memory
        entries.push_back(static_cast<std::uint8_t>(palette[i]));
    }
    name.palette = '_' + hex(xxh64(entries));
    return name;
}

std::filesystem::path TexturePack::folder_of(const std::filesystem::path& all, const std::string& game_id) {
    std::error_code ec;
    if (all.empty() || game_id.size() < 3) return {};
    for (const auto& name : {game_id, game_id.substr(0, 3)})
        if (std::filesystem::is_directory(all / name, ec)) return all / name;
    // A pack as it comes: any name, and inside a file that only says whose it is, <game>.txt.
    const auto whole = lower(game_id) + ".txt", letters = lower(game_id.substr(0, 3)) + ".txt";
    using Folder = std::filesystem::directory_iterator;
    for (Folder it(all, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code inside;
        if (!it->is_directory(inside)) continue;
        using Iterator = std::filesystem::recursive_directory_iterator;
        for (Iterator file(it->path(), std::filesystem::directory_options::skip_permission_denied, inside), last; !inside && file != last; file.increment(inside)) {
            if (file->path().extension() != ".txt") continue;
            try {
                if (const auto name = lower(file->path().filename().string()); name == whole || name == letters) return it->path();
            } catch (const std::system_error&) {  // a name this system cannot write
            }
        }
    }
    return {};
}

std::unique_ptr<TexturePack> TexturePack::open(const std::filesystem::path& folder, Make make, ReadPng read_png,
                                               std::size_t budget) {
    std::unique_ptr<TexturePack> pack(new TexturePack(std::move(make), std::move(read_png), budget));
    std::error_code ec;
    using Iterator = std::filesystem::recursive_directory_iterator;
    for (Iterator it(folder, std::filesystem::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code ignored;
        if (!it->is_regular_file(ignored)) continue;
        const auto extension = lower(it->path().extension().string());
        if (extension != ".png" && extension != ".dds") continue;
        std::string name;
        try {
            name = lower(it->path().stem().string());
        } catch (const std::system_error&) {
            continue;  // no name of a texture
        }
        if (!name.starts_with("tex1_")) continue;
        if (const auto arbitrary = name.rfind("_arb"); arbitrary != std::string::npos) name.erase(arbitrary, 4);
        if (pack->by_name_.emplace(name, static_cast<std::uint32_t>(pack->pictures_.size())).second)
            pack->pictures_.push_back({.path = it->path()});
    }
    if (pack->pictures_.empty()) return nullptr;
    for (int i = 0; i < 2; ++i) pack->threads_.emplace_back([p = pack.get()] { p->serve(); });
    return pack;
}

TexturePack::~TexturePack() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
    }
    wanted_changed_.notify_all();
    for (auto& t : threads_) t.join();
}

std::uint32_t TexturePack::find(const TextureName& name) const {
    for (const auto& text : {name.full(), name.base + '_' + name.texture + "_$_" + name.format, name.base + "_$" + name.palette + '_' + name.format})
        if (const auto it = by_name_.find(text); it != by_name_.end()) return it->second;
    return kNone;
}

TexturePack::State TexturePack::get(std::uint32_t picture, Made& made) {
    std::lock_guard lock(mutex_);
    auto& p = pictures_[picture];
    if (p.state == State::Ready) {
        made = p.made.lock();
        if (made) {
            const auto it = std::ranges::find(recent_, picture, &std::pair<std::uint32_t, Made>::first);
            if (it == recent_.end()) recent_.emplace_front(picture, made);
            else recent_.splice(recent_.begin(), recent_, it);
            return State::Ready;
        }
        p.state = State::Waiting;  // nothing drew it any more
        p.asked = false;
    }
    p.last_asked = std::chrono::steady_clock::now();
    if (p.state == State::Waiting && !p.asked) {
        p.asked = true;
        wanted_.push_back(picture);
        wanted_changed_.notify_one();
    }
    return p.state;
}

std::size_t TexturePack::bytes() const {
    std::size_t total = 0;
    for (const auto& p : pictures_)
        if (!p.made.expired()) total += p.bytes;
    return total;
}

bool TexturePack::make_room() {
    auto used = bytes();
    for (auto it = recent_.end(); used > budget_ && it != recent_.begin();) {
        --it;
        if (it->second.use_count() > 1) continue;
        used -= pictures_[it->first].bytes;
        it = recent_.erase(it);
    }
    return used <= budget_;
}

TexturePack::Counters TexturePack::counters() const {
    std::lock_guard lock(mutex_);
    auto counters = counters_;
    counters.bytes = bytes();
    return counters;
}

std::optional<PackPicture> TexturePack::read(const std::filesystem::path& path) const {
    if (lower(path.extension().string()) == ".png") {
        auto picture = read_png_ ? read_png_(path) : std::nullopt;
        if (picture) add_levels(*picture);
        return picture;
    }
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size > kLongestFile) return {};
    std::ifstream file(path, std::ios::binary);
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (!file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()))) return {};
    auto picture = read_dds(bytes);
    if (picture) add_levels(*picture);
    return picture;
}

void TexturePack::serve() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);  // the game goes first
#endif
    std::unique_lock lock(mutex_);
    for (;;) {
        wanted_changed_.wait(lock, [&] { return stop_ || !wanted_.empty(); });
        if (stop_) return;
        const auto number = wanted_.back();
        wanted_.pop_back();
        // What is still drawn is asked for again with every picture that comes.
        constexpr auto kForgotten = std::chrono::seconds(2);
        if (!make_room() || std::chrono::steady_clock::now() - pictures_[number].last_asked > kForgotten) {
            pictures_[number].asked = false;
            // Whoever waits for one that was left out can try again now and then.
            if (const auto now = std::chrono::steady_clock::now(); now - last_left_out_ > std::chrono::seconds(1)) {
                last_left_out_ = now;
                changes_.fetch_add(1, std::memory_order_release);
            }
            continue;
        }
        const auto path = pictures_[number].path;
        lock.unlock();
        Made made;
        std::size_t bytes = 0;
        try {
            if (const auto picture = read(path)) {
                bytes = picture->bytes.size();
                made = make_(*picture);
            }
        } catch (const std::exception& e) {
            std::cerr << e.what() << '\n';
        }
        if (!made) std::cerr << "This picture of the texture pack cannot be used: " << path.filename().string() << '\n';
        lock.lock();
        auto& p = pictures_[number];
        if (made) {
            p.made = made;
            p.bytes = bytes;
            p.state = State::Ready;
            recent_.emplace_front(number, std::move(made));
            ++counters_.loaded;
        } else {
            p.state = State::Failed;
            ++counters_.failed;
        }
        changes_.fetch_add(1, std::memory_order_release);
    }
}

}  // namespace ezy::gc::gx
