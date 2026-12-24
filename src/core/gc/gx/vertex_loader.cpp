#include "gc/gx/vertex_loader.hpp"

#include "gc/gx/primitives.hpp"

#include <array>
#include <bit>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#if defined(_MSC_VER)
#include <stdlib.h>
#endif
#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace ezy::gc::gx {

namespace {
enum : std::uint32_t { kNotPresent = 0, kDirect = 1, kIndex8 = 2, kIndex16 = 3 };
enum : std::uint32_t { kU8 = 0, kS8 = 1, kU16 = 2, kS16 = 3 };  // 4-7: f32

std::uint32_t field(std::uint32_t word, unsigned shift, unsigned bits) { return (word >> shift) & ((1u << bits) - 1); }
std::uint32_t component_bytes(std::uint32_t format) { return format < 2 ? 1 : format < 4 ? 2 : 4; }
std::uint32_t index_bytes(std::uint32_t mode) { return mode == kIndex8 ? 1 : 2; }
// Colors: RGB565, RGB888, RGB888x, RGBA4444, RGBA6666, RGBA8888 (ColorFormat).
constexpr std::uint32_t kColorBytes[6] = {2, 3, 4, 2, 3, 4};

// One attribute: how it is sent (mode), its component format and count, its scale, and the
// bytes in its value. An indexed vertex only carries the index itself.
struct Attr {
    std::uint32_t mode = kNotPresent;
    std::uint32_t format = 0;
    unsigned components = 0;  // per index (direct: all of them)
    float scale = 1.0f;
    std::uint32_t bytes = 0; // size of the value, including when fetched by index

    std::uint32_t stream_bytes() const {
        if (mode == kNotPresent) return 0;
        return mode == kDirect ? bytes : index_bytes(mode);
    }
};

struct Plan;
struct Reader;
// Decodes a whole primitive of one format into vertices that hold the defaults. See fast_load.
using LoadLoop = void (*)(const Plan&, Reader&, LoadedVertex*&, std::size_t count);

struct Plan {
    LoadLoop fast = nullptr;
    bool pos_matrix = false;
    bool tex_matrix[8]{};
    std::uint8_t tex_matrix_count = 0;
    std::uint8_t color_count = 0, tex_count = 0, color_mask = 0;
    Attr pos, normal;
    bool nbt = false, index3 = false;
    Attr color[2];
    Attr tex[8];
    std::uint32_t size = 0;
};

float frac_scale(std::uint32_t format, std::uint32_t frac) {
    return format >= 4 ? 1.0f : 1.0f / static_cast<float>(1u << frac);  // floats are not scaled
}

// Dolphin's FracAdjust for normals: value / 2^(bits - signed - 1).
float normal_scale(std::uint32_t format) {
    switch (format) {
        case kU8: return 1.0f / 128.0f;
        case kS8: return 1.0f / 64.0f;
        case kU16: return 1.0f / 32768.0f;
        case kS16: return 1.0f / 16384.0f;
        default: return 1.0f;
    }
}

// A position/normal/texture attribute of `components` values.
Attr component_attr(std::uint32_t mode, std::uint32_t format, unsigned components, float scale) {
    return {mode, format, components, scale, components * component_bytes(format)};
}

LoadLoop fast_loop(const Plan& plan);

Plan make_plan(const State& state, std::uint8_t vat) {
    const VertexFormat& vf = state.vertex_format();
    const std::uint32_t lo = vf.vcd_lo, hi = vf.vcd_hi;
    const std::uint32_t a = vf.vat_a[vat & 7], b = vf.vat_b[vat & 7], c = vf.vat_c[vat & 7];
    Plan p;
    p.pos_matrix = field(lo, 0, 1) != 0;
    p.size += p.pos_matrix ? 1 : 0;
    for (unsigned i = 0; i < 8; ++i) {
        p.tex_matrix[i] = field(lo, 1 + i, 1) != 0;
        if (p.tex_matrix[i]) p.tex_matrix_count = static_cast<std::uint8_t>(i + 1);
        p.size += p.tex_matrix[i] ? 1 : 0;
    }
    // Position: VAT_A PosElements 0, PosFormat 1-3, PosFrac 4-8.
    const std::uint32_t pos_format = field(a, 1, 3);
    p.pos = component_attr(field(lo, 9, 2), pos_format, field(a, 0, 1) ? 3 : 2, frac_scale(pos_format, field(a, 4, 5)));
    p.size += p.pos.stream_bytes();
    // Normal: NormalElements 9, NormalFormat 10-12, NormalIndex3 31.
    p.nbt = field(a, 9, 1) != 0;
    const std::uint32_t nrm_mode = field(lo, 11, 2), nrm_format = field(a, 10, 3);
    p.index3 = p.nbt && field(a, 31, 1) != 0 && nrm_mode != kDirect;
    p.normal = component_attr(nrm_mode, nrm_format, p.nbt && !p.index3 ? 9 : 3, normal_scale(nrm_format));
    p.size += p.normal.stream_bytes() * (p.index3 ? 3 : 1);
    // Colors: Color0Comp 14-16, Color1Comp 18-20.
    for (unsigned i = 0; i < 2; ++i) {
        Attr& col = p.color[i];
        col.mode = field(lo, 13 + 2 * i, 2);
        col.format = field(a, 14 + 4 * i, 3);
        if (col.mode == kNotPresent) continue;
        p.color_count = static_cast<std::uint8_t>(i + 1);
        p.color_mask = static_cast<std::uint8_t>(p.color_mask | 1u << i);
        if (col.mode == kDirect && col.format >= 6) {
            throw GxError("VAT group " + std::to_string(vat & 7) + ": color " + std::to_string(i) +
                              " is direct with the format " + std::to_string(col.format) +
                              ", which the hardware does not define",
                          col.format);
        }
        if (col.format < 6) col.bytes = kColorBytes[col.format];
        p.size += col.stream_bytes();
    }
    // Texture coordinates: elements bit, format (3 bits) and fraction (5 bits) per coordinate
    // (UVAT_group0-2); tex4's fraction is in VAT_C bits 0-4.
    struct TexBits {
        std::uint32_t word;
        unsigned elements;
        std::uint32_t frac_word;
        unsigned frac;
    };
    const TexBits bits[8] = {{a, 21, a, 25}, {b, 0, b, 4},   {b, 9, b, 13},  {b, 18, b, 22},
                             {b, 27, c, 0},  {c, 5, c, 9},   {c, 14, c, 18}, {c, 23, c, 27}};
    for (unsigned i = 0; i < 8; ++i) {
        const std::uint32_t format = field(bits[i].word, bits[i].elements + 1, 3);
        p.tex[i] = component_attr(field(hi, 2 * i, 2), format, field(bits[i].word, bits[i].elements, 1) ? 2 : 1,
                                  frac_scale(format, field(bits[i].frac_word, bits[i].frac, 5)));
        if (p.tex[i].mode != kNotPresent) p.tex_count = static_cast<std::uint8_t>(i + 1);
        p.size += p.tex[i].stream_bytes();
    }
    p.fast = fast_loop(p);
    return p;
}

// Adjacent draw commands often use identical descriptors. Cache only the
// decoded format, never array addresses, matrix indices or guest data.
const Plan& cached_plan(const State& state, std::uint8_t vat) {
    const auto& vf = state.vertex_format();
    const auto i = vat & 7;
    const std::array key{vf.vcd_lo, vf.vcd_hi, vf.vat_a[i], vf.vat_b[i], vf.vat_c[i]};
    struct Entry {
        bool valid = false;
        std::array<std::uint32_t, 5> key{};
        Plan plan;
    };
    static thread_local Entry last;
    if (!last.valid || last.key != key) {
        last.plan = make_plan(state, vat);
        last.key = key;
        last.valid = true;
    }
    return last.plan;
}

std::uint32_t be16(const std::uint8_t* q) { return std::uint32_t{q[0]} << 8 | q[1]; }
// Attribute arrays need not be aligned. Load exactly one word so an XYZ
// vector at the end of MEM1 never needs a fourth readable component.
float be_float(const std::uint8_t* q) {
    std::uint32_t v;
    std::memcpy(&v, q, sizeof(v));
    if constexpr (std::endian::native == std::endian::little)
        v = (v >> 24) | ((v >> 8) & 0xFF00) | ((v << 8) & 0xFF0000) | (v << 24);
    return std::bit_cast<float>(v);
}

// The whole vector shares one format. Choose the decoder once per attribute.
void integer_components(const std::uint8_t* q, const Attr& attr, unsigned n, float* out) {
    const auto decode = [&](auto read) {
        // Two and three components dominate texture coordinates, positions
        // and normals. Keep their loads bounded at the end of the array.
        if (n == 2 || n == 3) {
            out[0] = static_cast<float>(read(0u)) * attr.scale;
            out[1] = static_cast<float>(read(1u)) * attr.scale;
            if (n == 3) out[2] = static_cast<float>(read(2u)) * attr.scale;
            return;
        }
        for (unsigned i = 0; i < n; ++i) out[i] = static_cast<float>(read(i)) * attr.scale;
    };
    switch (attr.format) {
        case kU8: decode([&](unsigned i) { return q[i]; }); break;
        case kS8: decode([&](unsigned i) { return static_cast<std::int8_t>(q[i]); }); break;
        case kU16: decode([&](unsigned i) { return be16(q + i * 2); }); break;
        case kS16: decode([&](unsigned i) { return static_cast<std::int16_t>(be16(q + i * 2)); }); break;
    }
}

void components(const std::uint8_t* q, const Attr& attr, unsigned n, float* out) {
    if (attr.format < 4) return integer_components(q, attr, n, out);
    // Formats 4..7 all use unscaled floats. Keep ST and XYZ independent
    // of the general integer decoder and the nine-component NBT loop.
    if (n == 2 || n == 3) {
        out[0] = be_float(q);
        out[1] = be_float(q + 4);
        if (n == 3) out[2] = be_float(q + 8);
        return;
    }
    for (unsigned i = 0; i < n; ++i) out[i] = be_float(q + 4 * i);
}

// Converts n bits to 8 by replicating the top bits (Dolphin's Convert5To8 and friends).
std::uint32_t widen(std::uint32_t v, unsigned n) { return (v << (8 - n)) | (v >> (2 * n - 8)); }

std::uint32_t rgba(std::uint32_t r, std::uint32_t g, std::uint32_t b, std::uint32_t a) {
    return r | g << 8 | b << 16 | a << 24;
}

// VertexLoader_Color.cpp's SetCol565/SetCol4444/SetCol6666/Read24/Read32.
std::uint32_t color(const std::uint8_t* q, std::uint32_t format) {
    switch (format) {
        case 0: {
            const std::uint32_t v = be16(q);
            return rgba(widen(v >> 11 & 0x1F, 5), widen(v >> 5 & 0x3F, 6), widen(v & 0x1F, 5), 0xFF);
        }
        case 1:
        case 2: return rgba(q[0], q[1], q[2], 0xFF);
        case 3: {
            const std::uint32_t v = be16(q);
            return rgba((v >> 12 & 0xF) * 0x11, (v >> 8 & 0xF) * 0x11, (v >> 4 & 0xF) * 0x11, (v & 0xF) * 0x11);
        }
        case 4: {
            const std::uint32_t v = std::uint32_t{q[0]} << 16 | std::uint32_t{q[1]} << 8 | q[2];
            return rgba(widen(v >> 18 & 0x3F, 6), widen(v >> 12 & 0x3F, 6), widen(v >> 6 & 0x3F, 6), widen(v & 0x3F, 6));
        }
        default: return rgba(q[0], q[1], q[2], q[3]);
    }
}

[[noreturn]] void invalid_index(unsigned array, std::uint32_t index, std::uint32_t bytes, std::uint32_t at) {
    const char* what = array == array::kPosition ? "position" : array == array::kNormal ? "normal" :
                       array < array::kTexCoord0 ? "color" : "texture coordinate";
    char detail[160];
    std::snprintf(detail, sizeof(detail), "indexed %s (array %u, index %u) reads %u bytes at 0x%08X, outside MEM1",
                  what, array, index, bytes, at);
    throw GxError(detail, at);
}

// Reads indexed attributes from MEM1.
struct Reader {
    const State& state;
    std::span<const std::uint8_t> mem1;
    const std::uint8_t* cursor;

    std::uint32_t index(std::uint32_t mode) {
        const std::uint32_t i = mode == kIndex8 ? cursor[0] : be16(cursor);
        cursor += index_bytes(mode);
        return i;
    }
    // `bytes` at array entry `i`, `offset` bytes in.
    const std::uint8_t* fetch(unsigned array, std::uint32_t i, std::uint32_t offset, std::uint32_t bytes) const {
        const std::uint64_t at = std::uint64_t{state.array_base(array)} + std::uint64_t{i} * state.array_stride(array) + offset;
        if (at + bytes > mem1.size()) invalid_index(array, i, bytes, static_cast<std::uint32_t>(at));
        return mem1.data() + at;
    }
    // A position, normal or texture attribute's values: direct from the vertex, or indexed.
    void read(const Attr& attr, unsigned array, float* out) {
        if (attr.mode == kDirect) {
            components(cursor, attr, attr.components, out);
            cursor += attr.bytes;
            return;
        }
        const std::uint32_t i = index(attr.mode);
        components(fetch(array, i, 0, attr.bytes), attr, attr.components, out);
    }
};

// The formats nearly all of a race's vertices use: every attribute by a 16-bit index, an XYZ
// float position, and at most one s16 or float normal, one RGBA8888 color and one s16 ST
// coordinate. Any matrix index bytes may come first. The attributes, their order, the checks and
// the arithmetic are those of the general loop in append_vertices.
enum class FastNormal { None, S16, Float };

struct Array {
    const Reader& reader;
    unsigned id;
    std::uint32_t bytes;
    std::uint64_t base = reader.state.array_base(id), stride = reader.state.array_stride(id);
    // The last start at which `bytes` fit; negative if none does.
    std::int64_t last = static_cast<std::int64_t>(reader.mem1.size()) - static_cast<std::int64_t>(bytes);
    const std::uint8_t* data = reader.mem1.data();

    const std::uint8_t* at(std::uint32_t i) const {
        const auto start = base + i * stride;
        if (static_cast<std::int64_t>(start) > last) invalid_index(id, i, bytes, static_cast<std::uint32_t>(start));
        return data + start;
    }
};

// Two or three big-endian components, reading and writing no byte past them.
template <unsigned N>
void load_s16(const std::uint8_t* q, float scale, float* out) {
#if defined(_M_X64) || defined(__SSE2__)
    std::int32_t two;
    std::memcpy(&two, q, 4);
    auto v = _mm_cvtsi32_si128(two);
    if constexpr (N == 3) {
        std::uint16_t third;
        std::memcpy(&third, q + 4, 2);
        v = _mm_insert_epi16(v, third, 2);
    }
    v = _mm_or_si128(_mm_slli_epi16(v, 8), _mm_srli_epi16(v, 8));
    v = _mm_srai_epi32(_mm_unpacklo_epi16(v, v), 16);
    const auto f = _mm_mul_ps(_mm_cvtepi32_ps(v), _mm_set1_ps(scale));
    _mm_storel_pi(reinterpret_cast<__m64*>(out), f);
    if constexpr (N == 3) _mm_store_ss(out + 2, _mm_movehl_ps(f, f));
#else
    for (unsigned i = 0; i < N; ++i) out[i] = static_cast<float>(static_cast<std::int16_t>(be16(q + 2 * i))) * scale;
#endif
}
void load_floats3(const std::uint8_t* q, float* out) {
#if defined(_MSC_VER)
    // Integer moves: a NaN keeps its bits, as in be_float.
    std::uint64_t xy;
    unsigned long z;
    std::memcpy(&xy, q, 8);
    std::memcpy(&z, q + 8, 4);
    xy = std::rotl(std::uint64_t{_byteswap_uint64(xy)}, 32);  // x back in the low half
    z = _byteswap_ulong(z);
    std::memcpy(out, &xy, 8);
    std::memcpy(out + 2, &z, 4);
#else
    for (unsigned i = 0; i < 3; ++i) out[i] = be_float(q + 4 * i);
#endif
}

template <FastNormal Normal, bool Color, bool Tex>
void fast_load(const Plan& plan, Reader& r, LoadedVertex*& v, std::size_t count) {
    const Array positions{r, array::kPosition, 12};
    const Array normals{r, array::kNormal, Normal == FastNormal::Float ? 12u : 6u};
    const Array colors{r, array::kColor0, 4};
    const Array coords{r, array::kTexCoord0, 4};
    const float normal_scale = plan.normal.scale, tex_scale = plan.tex[0].scale;
    const auto matrix_bytes = plan.size - 2u * (1 + (Normal != FastNormal::None) + Color + Tex);
    const std::uint8_t* q = r.cursor;
    // A skipped vertex leaves no gap: `v` only advances past the ones kept.
    for (; count > 0; --count, q += plan.size) {
        const std::uint8_t* index = q + matrix_bytes;
        const auto position = be16(index);
        if (position == 0xFFFF) continue;
        if (matrix_bytes) {
            const std::uint8_t* m = q;
            if (plan.pos_matrix) v->pos_matrix = *m++ & 0x3F;
            for (unsigned i = 0; i < plan.tex_matrix_count; ++i)
                if (plan.tex_matrix[i]) v->tex_matrix[i] = *m++ & 0x3F;
        }
        load_floats3(positions.at(position), v->pos);
        if constexpr (Normal != FastNormal::None) {
            const auto* n = normals.at(be16(index += 2));
            if constexpr (Normal == FastNormal::Float) load_floats3(n, v->normal);
            else load_s16<3>(n, normal_scale, v->normal);
        }
        if constexpr (Color) std::memcpy(&v->color[0], colors.at(be16(index += 2)), 4);
        if constexpr (Tex) {
            load_s16<2>(coords.at(be16(index += 2)), tex_scale, v->tex[0]);
        }
        ++v;
    }
    r.cursor = q;
}

LoadLoop fast_loop(const Plan& p) {
    // color() gives the four bytes in memory order.
    if constexpr (std::endian::native != std::endian::little) return nullptr;
    const auto indexed = [](const Attr& attr) { return attr.mode == kIndex16; };
    if (!indexed(p.pos) || p.pos.format < 4 || p.pos.components != 3) return nullptr;
    auto normal = FastNormal::None;
    if (p.normal.mode != kNotPresent) {
        if (!indexed(p.normal) || p.nbt || (p.normal.format != kS16 && p.normal.format < 4)) return nullptr;
        normal = p.normal.format == kS16 ? FastNormal::S16 : FastNormal::Float;
    }
    if (p.color_count > 1 || p.tex_count > 1) return nullptr;
    const bool color = p.color_count == 1, tex = p.tex_count == 1;
    if (color && (!indexed(p.color[0]) || p.color[0].format != 5)) return nullptr;
    if (tex && (!indexed(p.tex[0]) || p.tex[0].format != kS16 || p.tex[0].components != 2)) return nullptr;
    const auto pick = [&]<FastNormal N>() -> LoadLoop {
        if (color) return tex ? &fast_load<N, true, true> : &fast_load<N, true, false>;
        return tex ? &fast_load<N, false, true> : &fast_load<N, false, false>;
    };
    if (normal == FastNormal::S16) return pick.template operator()<FastNormal::S16>();
    if (normal == FastNormal::Float) return pick.template operator()<FastNormal::Float>();
    return pick.template operator()<FastNormal::None>();
}
}  // namespace

std::uint32_t loader_vertex_size(const State& state, std::uint8_t vat) { return make_plan(state, vat).size; }

std::vector<LoadedVertex> load_vertices(const State& state, std::uint8_t vat, std::span<const std::uint8_t> data,
                                        std::uint16_t count, std::span<const std::uint8_t> mem1) {
    std::vector<LoadedVertex> out;
    append_vertices(out, state, vat, data, count, mem1);
    return out;
}

void append_vertices(std::vector<LoadedVertex>& out, const State& state, std::uint8_t vat,
                     std::span<const std::uint8_t> data, std::uint16_t count, std::span<const std::uint8_t> mem1) {
    const Plan& plan = cached_plan(state, vat);
    // The FIFO sizes primitives with gx_vertex; the loader must read the same bytes.
    assert(state.vertex_format().vertex_size(vat & 7u) == plan.size);
    for (unsigned i = 0; i < 2; ++i) {
        if (plan.color[i].mode != kNotPresent && plan.color[i].format >= 6) {
            throw GxError("VAT group " + std::to_string(vat & 7) + ": color " + std::to_string(i) + " has the format " +
                              std::to_string(plan.color[i].format) + ", which the hardware does not define",
                          plan.color[i].format);
        }
    }
    if (data.size() != std::size_t{count} * plan.size) {
        throw GxError("primitive of " + std::to_string(count) + " vertices of " + std::to_string(plan.size) +
                          " bytes (VAT group " + std::to_string(vat & 7) + ") with " + std::to_string(data.size()) +
                          " bytes of vertex data",
                      static_cast<std::uint32_t>(data.size()));
    }
    const std::uint32_t ind_a = state.xf_matrix_index_a(), ind_b = state.xf_matrix_index_b();

    LoadedVertex defaults;
    defaults.has_normal = plan.normal.mode != kNotPresent;
    defaults.color_count = plan.color_count;
    defaults.color_mask = plan.color_mask;
    defaults.tex_count = plan.tex_count;
    defaults.color[0] = defaults.color[1] = 0xFFFFFFFF;
    // Matrix indices (XF MATRIXINDA: position 0-5, tex0-3 6-29; MATRIXINDB: tex4-7 0-23).
    defaults.pos_matrix = static_cast<std::uint8_t>(ind_a & 0x3F);
    for (unsigned i = 0; i < 8; ++i) {
        const std::uint32_t word = i < 4 ? ind_a : ind_b, shift = i < 4 ? 6 * (i + 1) : 6 * (i - 4);
        defaults.tex_matrix[i] = static_cast<std::uint8_t>(word >> shift & 0x3F);
    }
    Reader r{state, mem1, data.data()};
    if (plan.fast) {
        const auto before = out.size();
        out.resize(before + count, defaults);
        auto* v = out.data() + before;
        plan.fast(plan, r, v, count);
        out.resize(static_cast<std::size_t>(v - out.data()));  // without the skipped ones
        return;
    }
    if (out.empty()) out.reserve(count);
    for (std::uint32_t n = 0; n < count; ++n) {
        const std::uint8_t* const start = r.cursor;
        auto& v = out.emplace_back(defaults);
        if (plan.pos_matrix) v.pos_matrix = *r.cursor++ & 0x3F;
        for (unsigned i = 0; i < plan.tex_matrix_count; ++i)
            if (plan.tex_matrix[i]) v.tex_matrix[i] = *r.cursor++ & 0x3F;

        // Position. An index of all ones skips the vertex (Dolphin's Pos_ReadIndex/SkipVertex).
        if (plan.pos.mode == kDirect) {
            r.read(plan.pos, array::kPosition, v.pos);
        } else if (plan.pos.mode != kNotPresent) {
            const std::uint32_t i = r.index(plan.pos.mode);
            if (i == (plan.pos.mode == kIndex8 ? 0xFFu : 0xFFFFu)) {
                r.cursor = start + plan.size;
                out.pop_back();
                continue;
            }
            components(r.fetch(array::kPosition, i, 0, plan.pos.bytes),
                       plan.pos, plan.pos.components, v.pos);
        }

        // Normal (and tangent, binormal).
        if (plan.normal.mode != kNotPresent && !plan.nbt) {
            r.read(plan.normal, array::kNormal, v.normal);
        } else if (plan.normal.mode != kNotPresent) {
            float nbt[9]{};
            if (plan.index3) {
                const auto triple = plan.normal.bytes;
                for (std::uint32_t k = 0; k < 3; ++k) {
                    const std::uint32_t i = r.index(plan.normal.mode);
                    components(r.fetch(array::kNormal, i, k * triple, triple), plan.normal, 3, nbt + 3 * k);
                }
            } else {
                r.read(plan.normal, array::kNormal, nbt);
            }
            for (unsigned k = 0; k < 3; ++k) {
                v.normal[k] = nbt[k];
                v.tangent[k] = nbt[3 + k];
                v.binormal[k] = nbt[6 + k];
            }
        }

        // Colors.
        for (unsigned c = 0; c < 2; ++c) {
            const Attr& attr = plan.color[c];
            if (attr.mode == kNotPresent) continue;
            if (attr.mode == kDirect) {
                v.color[c] = color(r.cursor, attr.format);
                r.cursor += attr.bytes;
            } else {
                const std::uint32_t i = r.index(attr.mode);
                v.color[c] = color(r.fetch(array::kColor0 + c, i, 0, attr.bytes), attr.format);
            }
        }

        // Texture coordinates.
        for (unsigned t = 0; t < plan.tex_count; ++t) {
            if (plan.tex[t].mode != kNotPresent) r.read(plan.tex[t], array::kTexCoord0 + t, v.tex[t]);
        }

        assert(r.cursor == start + plan.size);
    }
}

void load_batch(const RawBatch& batch, const State& state, std::span<const std::uint8_t> mem1,
                std::vector<PrimitiveRange>& ranges, std::vector<LoadedVertex>& vertices) {
    for (auto left = batch.commands; !left.empty();) {
        const auto count = static_cast<std::uint16_t>(be16(left.data() + 1));
        const auto size = std::size_t{count} * batch.vertex_bytes;
        const auto first = vertices.size();
        append_vertices(vertices, state, batch.vat, left.subspan(3, size), count, mem1);
        ranges.push_back({static_cast<std::uint8_t>((left[0] & 0x78) >> 3), vertices.size() - first});
        left = left.subspan(3 + size);
    }
}

void take_last_normal(const RawBatch& batch, State& state, std::span<const std::uint8_t> mem1) {
    if (!loads_normals(state)) return;
    static thread_local std::vector<LoadedVertex> vertices;  // its storage
    vertices.clear();
    const auto take = [&] {
        if (vertices.empty()) return false;
        const auto& normal = vertices.back().normal;
        state.set_last_normal({normal[0], normal[1], normal[2]});
        return true;
    };
    // The last vertex that is not skipped, nearly always the very last.
    const auto command = batch.commands.subspan(batch.last);
    for (auto n = be16(command.data() + 1); n > 0; --n) {
        append_vertices(vertices, state, batch.vat, command.subspan(3 + std::size_t{n - 1} * batch.vertex_bytes, batch.vertex_bytes), 1, mem1);
        if (take()) return;
    }
    std::vector<PrimitiveRange> ranges;
    load_batch(batch, state, mem1, ranges, vertices);
    take();
}

}  // namespace ezy::gc::gx
