#include "gc/gx/vertex_loader.hpp"

#include <bit>
#include <cassert>
#include <cstdio>
#include <string>

namespace ezy::gc::gx {

namespace {
enum : std::uint32_t { kNotPresent = 0, kDirect = 1, kIndex8 = 2, kIndex16 = 3 };
enum : std::uint32_t { kU8 = 0, kS8 = 1, kU16 = 2, kS16 = 3 };  // 4-7: f32

std::uint32_t field(std::uint32_t word, unsigned shift, unsigned bits) { return (word >> shift) & ((1u << bits) - 1); }
std::uint32_t component_bytes(std::uint32_t format) { return format < 2 ? 1 : format < 4 ? 2 : 4; }
std::uint32_t index_bytes(std::uint32_t mode) { return mode == kIndex8 ? 1 : 2; }
// Colors: RGB565, RGB888, RGB888x, RGBA4444, RGBA6666, RGBA8888 (ColorFormat).
constexpr std::uint32_t kColorBytes[6] = {2, 3, 4, 2, 3, 4};

std::string hex32(std::uint32_t value) {
    char b[11];
    std::snprintf(b, sizeof b, "0x%08X", value);
    return b;
}

// One attribute: how it is sent (mode), its component format and count, its scale, and the
// bytes it takes in the vertex.
struct Attr {
    std::uint32_t mode = kNotPresent;
    std::uint32_t format = 0;
    unsigned components = 0;  // per index (direct: all of them)
    float scale = 1.0f;
    std::uint32_t bytes = 0;
};

struct Plan {
    bool pos_matrix = false;
    bool tex_matrix[8]{};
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
    Attr a{mode, format, components, scale, 0};
    if (mode == kDirect) a.bytes = components * component_bytes(format);
    else if (mode != kNotPresent) a.bytes = index_bytes(mode);
    return a;
}

Plan make_plan(const State& state, std::uint8_t vat) {
    const VertexFormat& vf = state.vertex_format();
    const std::uint32_t lo = vf.vcd_lo, hi = vf.vcd_hi;
    const std::uint32_t a = vf.vat_a[vat & 7], b = vf.vat_b[vat & 7], c = vf.vat_c[vat & 7];
    Plan p;
    p.pos_matrix = field(lo, 0, 1) != 0;
    p.size += p.pos_matrix ? 1 : 0;
    for (unsigned i = 0; i < 8; ++i) {
        p.tex_matrix[i] = field(lo, 1 + i, 1) != 0;
        p.size += p.tex_matrix[i] ? 1 : 0;
    }
    // Position: VAT_A PosElements 0, PosFormat 1-3, PosFrac 4-8.
    const std::uint32_t pos_format = field(a, 1, 3);
    p.pos = component_attr(field(lo, 9, 2), pos_format, field(a, 0, 1) ? 3 : 2, frac_scale(pos_format, field(a, 4, 5)));
    p.size += p.pos.bytes;
    // Normal: NormalElements 9, NormalFormat 10-12, NormalIndex3 31.
    p.nbt = field(a, 9, 1) != 0;
    const std::uint32_t nrm_mode = field(lo, 11, 2), nrm_format = field(a, 10, 3);
    p.index3 = p.nbt && field(a, 31, 1) != 0 && nrm_mode != kDirect;
    p.normal = component_attr(nrm_mode, nrm_format, p.nbt && !p.index3 ? 9 : 3, normal_scale(nrm_format));
    if (p.index3) p.normal.bytes *= 3;
    p.size += p.normal.bytes;
    // Colors: Color0Comp 14-16, Color1Comp 18-20.
    for (unsigned i = 0; i < 2; ++i) {
        Attr& col = p.color[i];
        col.mode = field(lo, 13 + 2 * i, 2);
        col.format = field(a, 14 + 4 * i, 3);
        if (col.mode == kNotPresent) continue;
        if (col.mode == kDirect) {
            if (col.format >= 6) {
                throw GxError("VAT group " + std::to_string(vat & 7) + ": color " + std::to_string(i) +
                                  " is direct with the format " + std::to_string(col.format) +
                                  ", which the hardware does not define",
                              col.format);
            }
            col.bytes = kColorBytes[col.format];
        } else {
            col.bytes = index_bytes(col.mode);
        }
        p.size += col.bytes;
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
        p.size += p.tex[i].bytes;
    }
    return p;
}

std::uint32_t be16(const std::uint8_t* q) { return std::uint32_t{q[0]} << 8 | q[1]; }
std::uint32_t be32(const std::uint8_t* q) { return be16(q) << 16 | be16(q + 2); }

// One component, unscaled.
float component(const std::uint8_t* q, std::uint32_t format) {
    switch (format) {
        case kU8: return static_cast<float>(q[0]);
        case kS8: return static_cast<float>(static_cast<std::int8_t>(q[0]));
        case kU16: return static_cast<float>(be16(q));
        case kS16: return static_cast<float>(static_cast<std::int16_t>(be16(q)));
        default: return std::bit_cast<float>(be32(q));
    }
}

void components(const std::uint8_t* q, const Attr& attr, unsigned n, float* out) {
    const std::uint32_t step = component_bytes(attr.format);
    for (unsigned i = 0; i < n; ++i) out[i] = component(q + i * step, attr.format) * attr.scale;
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
    const std::uint8_t* fetch(unsigned array, std::uint32_t i, std::uint32_t offset, std::uint32_t bytes,
                              const char* what) const {
        const std::uint64_t at = std::uint64_t{state.array_base(array)} + std::uint64_t{i} * state.array_stride(array) + offset;
        if (at + bytes > mem1.size()) {
            throw GxError(std::string("indexed ") + what + " (array " + std::to_string(array) + ", index " +
                              std::to_string(i) + ") reads " + std::to_string(bytes) + " bytes at " +
                              hex32(static_cast<std::uint32_t>(at)) + ", outside MEM1",
                          static_cast<std::uint32_t>(at));
        }
        return mem1.data() + at;
    }
    // A position, normal or texture attribute's values: direct from the vertex, or indexed.
    void read(const Attr& attr, unsigned array, const char* what, float* out) {
        if (attr.mode == kDirect) {
            components(cursor, attr, attr.components, out);
            cursor += attr.bytes;
            return;
        }
        const std::uint32_t i = index(attr.mode);
        components(fetch(array, i, 0, attr.components * component_bytes(attr.format), what), attr, attr.components, out);
    }
};
}  // namespace

std::uint32_t loader_vertex_size(const State& state, std::uint8_t vat) { return make_plan(state, vat).size; }

std::vector<LoadedVertex> load_vertices(const State& state, std::uint8_t vat, std::span<const std::uint8_t> data,
                                        std::uint16_t count, std::span<const std::uint8_t> mem1) {
    const Plan plan = make_plan(state, vat);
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
    std::uint8_t color_count = 0, tex_count = 0, color_mask = 0;
    for (unsigned i = 0; i < 2; ++i) {
        if (plan.color[i].mode != kNotPresent) {
            color_count = static_cast<std::uint8_t>(i + 1);
            color_mask = static_cast<std::uint8_t>(color_mask | 1u << i);
        }
    }
    for (unsigned i = 0; i < 8; ++i)
        if (plan.tex[i].mode != kNotPresent) tex_count = static_cast<std::uint8_t>(i + 1);
    const std::uint32_t ind_a = state.xf_matrix_index_a(), ind_b = state.xf_matrix_index_b();

    std::vector<LoadedVertex> out;
    out.reserve(count);
    Reader r{state, mem1, data.data()};
    for (std::uint32_t n = 0; n < count; ++n) {
        const std::uint8_t* const start = r.cursor;
        LoadedVertex v;
        v.has_normal = plan.normal.mode != kNotPresent;
        v.color_count = color_count;
        v.color_mask = color_mask;
        v.tex_count = tex_count;
        v.color[0] = v.color[1] = 0xFFFFFFFF;
        // Matrix indices (XF MATRIXINDA: position 0-5, tex0-3 6-29; MATRIXINDB: tex4-7 0-23).
        v.pos_matrix = static_cast<std::uint8_t>(ind_a & 0x3F);
        for (unsigned i = 0; i < 8; ++i) {
            const std::uint32_t word = i < 4 ? ind_a : ind_b, shift = i < 4 ? 6 * (i + 1) : 6 * (i - 4);
            v.tex_matrix[i] = static_cast<std::uint8_t>(word >> shift & 0x3F);
        }
        if (plan.pos_matrix) v.pos_matrix = *r.cursor++ & 0x3F;
        for (unsigned i = 0; i < 8; ++i)
            if (plan.tex_matrix[i]) v.tex_matrix[i] = *r.cursor++ & 0x3F;

        // Position. An index of all ones skips the vertex (Dolphin's Pos_ReadIndex/SkipVertex).
        if (plan.pos.mode == kDirect) {
            r.read(plan.pos, array::kPosition, "position", v.pos);
        } else if (plan.pos.mode != kNotPresent) {
            const std::uint32_t i = r.index(plan.pos.mode);
            if (i == (plan.pos.mode == kIndex8 ? 0xFFu : 0xFFFFu)) {
                r.cursor = start + plan.size;
                continue;
            }
            components(r.fetch(array::kPosition, i, 0, plan.pos.components * component_bytes(plan.pos.format), "position"),
                       plan.pos, plan.pos.components, v.pos);
        }

        // Normal (and tangent, binormal).
        if (plan.normal.mode != kNotPresent) {
            float nbt[9]{};
            if (plan.index3) {
                const std::uint32_t triple = 3 * component_bytes(plan.normal.format);
                for (std::uint32_t k = 0; k < 3; ++k) {
                    const std::uint32_t i = r.index(plan.normal.mode);
                    components(r.fetch(array::kNormal, i, k * triple, triple, "normal"), plan.normal, 3, nbt + 3 * k);
                }
            } else {
                r.read(plan.normal, array::kNormal, "normal", nbt);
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
                v.color[c] = color(r.fetch(array::kColor0 + c, i, 0, kColorBytes[attr.format], "color"), attr.format);
            }
        }

        // Texture coordinates.
        for (unsigned t = 0; t < 8; ++t) {
            if (plan.tex[t].mode != kNotPresent) r.read(plan.tex[t], array::kTexCoord0 + t, "texture coordinate", v.tex[t]);
        }

        assert(r.cursor == start + plan.size);
        out.push_back(v);
    }
    return out;
}

}  // namespace ezy::gc::gx
