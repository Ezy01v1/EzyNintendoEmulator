#pragma once

#include <list>
#include <unordered_map>
#include <vector>

#include "gc/gx/backend.hpp"
#include "gc/gx/texture_pack.hpp"
#include "gc/mem1_writes.hpp"

namespace ezy::gc::gx {

class State;

class TextureCache {
public:
    explicit TextureCache(Backend& backend) : backend_(backend) {}
    ~TextureCache();
    TextureCache(const TextureCache&) = delete;
    TextureCache& operator=(const TextureCache&) = delete;

    TextureHandle get(const State& state, unsigned unit);
    void set_draw_fence(std::function<void()> fence) { fence_ = std::move(fence); }
    // Offers a texture the GPU already holds for an unpaletted image.
    using Resident = std::function<TextureHandle(std::uint32_t address, TextureFormat, int width, int height, unsigned levels)>;
    void set_resident(Resident resident) { resident_ = std::move(resident); }
    // For a texture whose copies on the GPU cover only a part (DeferredCopies::can_overlay, overlay).
    struct Overlay {
        std::function<bool(std::uint32_t address, TextureFormat, int width, int height)> can;
        std::function<TextureHandle(std::uint32_t address, TextureFormat, int width, int height, TextureHandle base, std::uint64_t version)> draw;
    };
    void set_overlay(Overlay overlay) { overlay_ = std::move(overlay); }
    // Called before the bytes of a texture are read from MEM1.
    void set_before_read(std::function<void(std::uint32_t address, std::size_t bytes)> f) { before_read_ = std::move(f); }
    // With generations, textures on pages nobody has written need no comparison.
    void set_mem1_writes(Mem1Writes writes) {
        writes_ = writes;
        for (auto& entry : entries_) entry.written = ~std::uint64_t{0};
    }
    // Draws with the pictures of a pack where it has one (not owned; nullptr, the default: none).
    void set_pack(TexturePack* pack) { pack_ = pack; }
    // Called with every new texture: its name in a pack and the largest level, 0xAABBGGRR.
    using Seen = std::function<void(const TextureName&, int width, int height, std::span<const std::uint32_t>)>;
    void set_seen(Seen seen) { seen_ = std::move(seen); }
    [[nodiscard]] std::uint64_t pack_textures() const { return pack_textures_; }  // drawn from the pack so far
    // Binds, with their samplers, the texture maps draw.pixel reads: those of the TEV stages
    // that sample and those of the indirect stages in use (even with no texgens).
    // Nonzero epochs belong to one FIFO and must change whenever MEM1 could have changed.
    void bind_draw_textures(const State& state, DrawState& draw, std::uint64_t epoch = 0);

private:
    struct Found {
        TextureHandle handle;
        bool pack = false;  // a picture of the pack, of any size and with all its levels
    };
    Found lookup(const State& state, unsigned unit, std::uint64_t epoch, bool overlays = true);
    struct Entry {
        TextureKey key;
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint16_t> palette;
        TextureHandle handle;
        std::size_t cost;
        std::uint64_t verified_epoch;
        std::uint64_t written;  // Mem1Writes::sum of its pages when the bytes were last equal
        std::uint32_t picture = TexturePack::kNone;  // the pack's
        bool waiting = false;   // for that picture
        bool pack = false;      // `handle` is it
        TexturePack::Made made;
        std::uint32_t changes = 0;  // TexturePack::changes() at the last look
        std::uint64_t version = 0;  // no other entry has had it
    };
    // Changes the texture for its picture if that has come.
    void take_picture(Entry& entry);

    Backend& backend_;
    std::function<void()> fence_;
    Resident resident_;
    std::function<void(std::uint32_t, std::size_t)> before_read_;
    Overlay overlay_;
    std::uint64_t versions_ = 0;
    Mem1Writes writes_;
    TexturePack* pack_ = nullptr;
    Seen seen_;
    std::uint64_t pack_textures_ = 0;
    std::list<Entry> entries_;
    std::unordered_multimap<std::uint32_t, std::list<Entry>::iterator> by_address_;
    std::size_t resident_bytes_ = 0;
};

}  // namespace ezy::gc::gx
