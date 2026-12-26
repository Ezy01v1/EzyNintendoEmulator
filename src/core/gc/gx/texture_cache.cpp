#include "gc/gx/texture_cache.hpp"

#include <algorithm>
#include <bit>
#include <cstring>
#include <iterator>
#include <optional>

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
    // The cache always compares the actual bytes before reusing a handle.
    // Process the full tiles a word at a time for the backend's content key.
    while (image.size() >= sizeof(std::uint64_t)) {
        std::uint64_t chunk;
        std::memcpy(&chunk, image.data(), sizeof(chunk));
        hash = std::rotl(hash ^ chunk, 27) * 1099511628211ull;
        image = image.subspan(sizeof(chunk));
    }
    for (const auto byte : image) hash = (hash ^ byte) * 1099511628211ull;
    for (const auto word : palette) hash = (hash ^ word) * 1099511628211ull;
    return hash;
}

}  // namespace

TextureCache::~TextureCache() {
    for (const auto& entry : entries_) backend_.release_texture(entry.handle);
}

TextureHandle TextureCache::get(const State& state, unsigned unit) {
    return lookup(state, unit, 0).handle;
}

void TextureCache::take_picture(Entry& entry) {
    const auto changes = pack_->changes();
    if (entry.changes == changes) return;
    entry.changes = changes;
    TexturePack::Made made;
    const auto state = pack_->get(entry.picture, made);
    entry.waiting = state == TexturePack::State::Waiting;
    if (state != TexturePack::State::Ready) return;
    const auto handle = backend_.add_pack_texture(made);
    if (!handle.id) return;
    if (entry.handle.id) backend_.release_texture(entry.handle);
    entry.handle = handle;
    entry.pack = true;
    entry.made = std::move(made);
    ++pack_textures_;
}

TextureCache::Found TextureCache::lookup(const State& state, unsigned unit, std::uint64_t epoch, bool overlays) {
    if (unit >= 8) throw GxError("GX texture unit is outside 0..7", 0x88);
    if ((state.texture_register(0x8C, unit) & (1u << 21)) != 0) {
        throw GxError("manually cached GX textures are not implemented", 0x8C);
    }
    const auto image = state.texture_register(0x88, unit);
    const auto format = static_cast<TextureFormat>(image >> 20);
    const auto address = (state.texture_register(0x94, unit) << 5) & state.texture_mask();
    const auto levels = mip_levels(state, unit, image);
    std::size_t size = 0;
    for (unsigned level = 0; level < levels; ++level) {
        size += texture_size(format, mip_dimension(width(image), level), mip_dimension(height(image), level));
    }
    const auto mem1 = state.mem1();
    if (address + size > mem1.size()) throw GxError("GX texture is outside MEM1", 0x94);
    if (resident_ && palette_size(format) == 0) {
        if (const auto handle = resident_(address, format, width(image), height(image), levels); handle.id) return {handle};
    }
    overlays = overlays && overlay_.can && levels == 1 && palette_size(format) == 0 &&
               overlay_.can(address, format, width(image), height(image));
    if (!overlays && before_read_) before_read_(address, size);
    // What to draw with, once the texture of the bytes is there.
    const auto found = [&](const Entry& entry) -> Found {
        if (!overlays) return {entry.handle, entry.pack};
        if (!entry.pack)
            if (const auto handle = overlay_.draw(address, format, width(image), height(image), entry.handle, entry.version); handle.id) return {handle};
        return lookup(state, unit, 0, false);  // the bytes change now
    };
    const auto bytes = mem1.subspan(address, size);

    auto tlut = TlutFormat::IA8;
    std::uint32_t palette_reg = 0;
    std::span<const std::uint16_t> palette;
    if (const auto count = palette_size(format); count != 0) {
        palette_reg = state.texture_register(0x98, unit) & 0xFFF;
        tlut = static_cast<TlutFormat>(palette_reg >> 10);
        palette = state.palette((palette_reg & 0x3FF) * 256, count);
    }
    // The byte comparison detects changes from every MEM1 writer, including DMA. It is not
    // needed while no page of the texture has been written.
    // A texture drawn anew every frame (the shadows of Super Smash Bros. Melee) leaves hundreds of
    // versions at its address: after a first one that differs, the content hash tells which of the
    // others is worth comparing. Otherwise only a new backend texture needs it.
    std::optional<std::uint64_t> content;
    const auto written = writes_.generations && size ? writes_.sum(address, size) : 0;
    const auto [first, last] = by_address_.equal_range(address);
    for (auto it = first; it != last; ++it) {
        const auto entry = it->second;
        if (entry->key.image != image || entry->key.palette != palette_reg || entry->key.levels != levels ||
            !std::ranges::equal(entry->palette, palette)) continue;
        if ((epoch && entry->verified_epoch == epoch) || (writes_.generations && entry->written == written) ||
            ((!content || entry->key.content == *content) && std::ranges::equal(entry->bytes, bytes))) {
            // TLUT loads can change the palette even within a single display list.
            entry->verified_epoch = epoch;
            entry->written = written;
            entries_.splice(entries_.begin(), entries_, entry);
            if (entry->waiting && pack_) {
                if (fence_ && entry->changes != pack_->changes()) fence_();
                take_picture(*entry);
            }
            return found(*entry);
        }
        if (!content) content = content_hash(bytes, palette);
    }
    if (!content) content = content_hash(bytes, palette);

    ScopedTimer timer(backend_.profile, &Profile::new_texture);
    const TextureKey key{address, image, palette_reg, *content, levels};
    auto picture = TexturePack::kNone;
    std::optional<TextureName> name;
    if (pack_ || seen_) {
        name = texture_name(format, width(image), height(image), (state.texture_register(0x80, unit) & 0x60) != 0,
                            bytes.first(texture_size(format, width(image), height(image))), palette);
        if (pack_) picture = pack_->find(*name);
    }
    auto decoded = decode_texture(format, width(image), height(image), bytes, palette, tlut);
    if (seen_) seen_(*name, width(image), height(image), decoded);
    auto offset = texture_size(format, width(image), height(image));
    for (unsigned level = 1; level < levels; ++level) {
        const int w = mip_dimension(width(image), level), h = mip_dimension(height(image), level);
        const auto mip = decode_texture(format, w, h, bytes.subspan(offset), palette, tlut);
        decoded.insert(decoded.end(), mip.begin(), mip.end());
        offset += texture_size(format, w, h);
    }
    const auto cost = bytes.size_bytes() + palette.size_bytes() + decoded.size() * sizeof(std::uint32_t);
    // A backend without a queue of its own must not be drawing now.
    if (fence_) fence_();
    entries_.push_front({key, {bytes.begin(), bytes.end()}, {palette.begin(), palette.end()}, {}, cost, epoch, written});
    entries_.front().version = ++versions_;
    try {
        entries_.front().handle = backend_.texture(key, width(image), height(image), decoded);
        by_address_.emplace(address, entries_.begin());
        if (auto& entry = entries_.front(); picture != TexturePack::kNone) {
            entry.picture = picture;
            entry.waiting = true;
            entry.changes = pack_->changes() - 1;
            take_picture(entry);
        }
    } catch (...) {
        if (entries_.front().handle.id) backend_.release_texture(entries_.front().handle);
        entries_.pop_front();
        throw;
    }
    // Bound both small textures and the combined CPU + GPU payload. Keep at least
    // eight most recently used handles alive while binding a single draw.
    resident_bytes_ += cost;
    constexpr std::size_t budget = 96 * 1024 * 1024;
    while (entries_.size() > 1024 || (resident_bytes_ > budget && entries_.size() > 8)) {
        const auto victim = std::prev(entries_.end());
        const auto [begin, end] = by_address_.equal_range(victim->key.address);
        for (auto it = begin; it != end; ++it) {
            if (it->second == victim) {
                by_address_.erase(it);
                break;
            }
        }
        resident_bytes_ -= victim->cost;
        backend_.release_texture(victim->handle);
        entries_.pop_back();
    }
    return found(entries_.front());
}

void TextureCache::bind_draw_textures(const State& state, DrawState& draw, std::uint64_t epoch) {
    const auto bind = [&](unsigned unit) {
        unit &= 7;
        if (draw.textures[unit].id == 0) {
            draw.samplers[unit] = sampler(state, unit);
            const auto found = lookup(state, unit, epoch);
            draw.textures[unit] = found.handle;
            // A picture of a pack has more texels than the console's texture, and levels for when
            // they do not all fit on the screen, also where the console's needed none.
            if (auto& s = draw.samplers[unit]; found.pack && s.min_linear) {
                s.mip_linear = true;
                s.max_lod = 255;
            }
        }
    };
    const PixelShaderKey& key = draw.pixel;
    for (unsigned n = 0; n < key.stages && n < key.stage.size(); ++n) {
        if (key.stage[n].texture) bind(key.stage[n].texmap);
    }
    for (unsigned i = 0; i < key.ind_stages && i < key.indirect.size(); ++i) {
        if (key.indirect[i].used) bind(key.indirect[i].texmap);
    }
}

}  // namespace ezy::gc::gx
