#pragma once

#include <list>
#include <vector>

#include "gc/gx/backend.hpp"

namespace ezy::gc::gx {

class State;

class TextureCache {
public:
    explicit TextureCache(Backend& backend) : backend_(backend) {}
    ~TextureCache();
    TextureCache(const TextureCache&) = delete;
    TextureCache& operator=(const TextureCache&) = delete;

    TextureHandle get(const State& state, unsigned unit);
    // Binds, with their samplers, the texture maps draw.pixel reads: those of the TEV stages
    // that sample and those of the indirect stages in use (even with no texgens).
    void bind_draw_textures(const State& state, DrawState& draw);

private:
    struct Entry {
        TextureKey key;
        std::vector<std::uint8_t> bytes;
        std::vector<std::uint16_t> palette;
        TextureHandle handle;
    };

    Backend& backend_;
    std::list<Entry> entries_;
};

}  // namespace ezy::gc::gx
