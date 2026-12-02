#include "gc/gx/texture_cache.hpp"

#include <algorithm>
#include <bit>

#include "gc/gx/gx_state.hpp"
#include "gc/gx/texture_decode.hpp"

namespace ezy::gc::gx {
namespace {

int width(std::uint32_t image) { return static_cast<int>(image & 0x3FF) + 1; }
int height(std::uint32_t image) { return static_cast<int>(image >> 10 & 0x3FF) + 1; }
int mip_dimension(int base, unsigned level) { return std::max(1, base >> level); }

unsigned mip_levels(const State& state, unsigned unit, std::uint32_t image) {
    if ((state.texture_register(0x80, unit) & 0x60) == 0) return 1;
    const auto max_lod = state.texture_register(0x84, unit) >> 8 & 0xFF;
    const auto available = static_cast<unsigned>(std::bit_width(static_cast<unsigned>(std::max(width(image), height(image)))));
    return std::min(available, 1 + (max_lod + 15) / 16);
}

TextureSampler sampler(const State& state, unsigned unit) {
    const auto mode = state.texture_register(0x80, unit);
    const auto lod = state.texture_register(0x84, unit);
    const unsigned wrap_s = mode & 3, wrap_t = mode >> 2 & 3;
    if (wrap_s == 3 || wrap_t == 3) throw GxError("GX texture has an undefined wrap mode", 0x80);
    const unsigned min_lod = lod & 0xFF, max_lod = lod >> 8 & 0xFF;
    const unsigned mip_mode = mode >> 5 & 3;
    if (mip_mode == 3) throw GxError("GX texture has an undefined mip filter", 0x80);
    if (min_lod > max_lod) throw GxError("GX texture minimum LOD exceeds its maximum", 0x84);
    const int bias = static_cast<int>(mode >> 9 & 255);
    return {static_cast<TextureWrap>(wrap_s), static_cast<TextureWrap>(wrap_t),
            (mode & 0x80) != 0, (mode & 0x10) != 0, mip_mode == 2,
            bias < 128 ? bias : bias - 256, min_lod, max_lod};
}

std::uint64_t content_hash(std::span<const std::uint8_t> image, std::span<const std::uint16_t> palette) {
    std::uint64_t hash = 14695981039346656037ull;
    for (const auto byte : image) hash = (hash ^ byte) * 1099511628211ull;
    for (const auto word : palette) hash = (hash ^ word) * 1099511628211ull;
    return hash;
}

}  // namespace

TextureCache::~TextureCache() {
    for (const auto& entry : entries_) backend_.release_texture(entry.handle);
}

TextureHandle TextureCache::get(const State& state, unsigned unit) {
    if (unit >= 8) throw GxError("GX texture unit is outside 0..7", 0x88);
    if ((state.texture_register(0x8C, unit) & (1u << 21)) != 0) {
        throw GxError("manually cached GX textures are not implemented", 0x8C);
    }
    const auto image = state.texture_register(0x88, unit);
    const auto format = static_cast<TextureFormat>(image >> 20);
    const auto address = (state.texture_register(0x94, unit) << 5) & 0x01FFFFFF;
    const auto levels = mip_levels(state, unit, image);
    std::size_t size = 0;
    for (unsigned level = 0; level < levels; ++level) {
        size += texture_size(format, mip_dimension(width(image), level), mip_dimension(height(image), level));
    }
    const auto mem1 = state.mem1();
    if (address + size > mem1.size()) throw GxError("GX texture is outside MEM1", 0x94);
    const auto bytes = mem1.subspan(address, size);

    auto tlut = TlutFormat::IA8;
    std::uint32_t palette_reg = 0;
    std::span<const std::uint16_t> palette;
    if (const auto count = palette_size(format); count != 0) {
        palette_reg = state.texture_register(0x98, unit) & 0xFFF;
        tlut = static_cast<TlutFormat>(palette_reg >> 10);
        palette = state.palette((palette_reg & 0x3FF) * 256, count);
    }
    const TextureKey key{address, image, palette_reg, content_hash(bytes, palette), levels};
    const auto cached = std::ranges::find_if(entries_, [&](const Entry& entry) {
        return entry.key == key && std::ranges::equal(entry.bytes, bytes) && std::ranges::equal(entry.palette, palette);
    });
    if (cached != entries_.end()) {
        entries_.splice(entries_.begin(), entries_, cached);
        return entries_.front().handle;
    }

    auto decoded = decode_texture(format, width(image), height(image), bytes, palette, tlut);
    auto offset = texture_size(format, width(image), height(image));
    for (unsigned level = 1; level < levels; ++level) {
        const int w = mip_dimension(width(image), level), h = mip_dimension(height(image), level);
        const auto mip = decode_texture(format, w, h, bytes.subspan(offset), palette, tlut);
        decoded.insert(decoded.end(), mip.begin(), mip.end());
        offset += texture_size(format, w, h);
    }
    entries_.push_front({key, {bytes.begin(), bytes.end()}, {palette.begin(), palette.end()}, {}});
    try {
        entries_.front().handle = backend_.texture(key, width(image), height(image), decoded);
    } catch (...) {
        entries_.pop_front();
        throw;
    }
    constexpr std::size_t kCachedTextures = 32;  // A draw can reference at most eight units.
    if (entries_.size() > kCachedTextures) {
        backend_.release_texture(entries_.back().handle);
        entries_.pop_back();
    }
    return entries_.front().handle;
}

void TextureCache::bind_draw_textures(const State& state, DrawState& draw) {
    const auto genmode = state.bp(0x00);
    const unsigned coordinates = genmode & 15;
    if (coordinates == 0) return;
    const unsigned stages = (genmode >> 10 & 15) + 1;
    for (unsigned stage = 0; stage < stages; ++stage) {
        const auto order = state.tev_order(stage);
        if ((order & 0x40) == 0) continue;
        const unsigned unit = order & 7;
        if (draw.textures[unit].id == 0) {
            draw.samplers[unit] = sampler(state, unit);
            draw.textures[unit] = get(state, unit);
        }

        // The preview displays the last raw sample. The constant Z-texture pass keeps
        // its raster colour while TEV colour is pending.
        if (draw.depth.enable && (state.bp(0x43) & 0x40) == 0 && (state.bp(0xF5) & 0xC) != 0) continue;
        unsigned coordinate = order >> 3 & 7;
        if (coordinate >= coordinates) coordinate = 0;
        const auto scale_reg = static_cast<std::uint8_t>(0x30 + coordinate * 2);
        const auto image = state.texture_register(0x88, unit);
        const auto scale_s = static_cast<float>((state.bp(scale_reg) & 0xFFFF) + 1);
        const auto scale_t = static_cast<float>((state.bp(static_cast<std::uint8_t>(scale_reg + 1)) & 0xFFFF) + 1);
        draw.texture_preview = {static_cast<int>(unit), coordinate, scale_s / static_cast<float>(width(image)),
                                scale_t / static_cast<float>(height(image))};
    }
}

}  // namespace ezy::gc::gx
