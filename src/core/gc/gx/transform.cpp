#include "gc/gx/transform.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>

#if defined(_M_X64) || defined(__SSE2__)
#include <emmintrin.h>
#endif

// The math follows Dolphin master's VideoCommon (read 2026-11-28); each step names the function
// it mirrors. Floats stay floats where the shader computes in floats, and the lighting
// accumulates in integers where LightingShaderGen does.

namespace ezy::gc::gx {

namespace {

struct Vec3 {
    float x = 0, y = 0, z = 0;
};
Vec3 operator-(Vec3 a, Vec3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vec3 scale(Vec3 v, float k) { return {v.x * k, v.y * k, v.z * k}; }
// GLSL normalize: v / length(v) (a zero vector gives NaN, as on the GPU).
Vec3 normalize(Vec3 v) { return scale(v, 1.0f / std::sqrt(dot(v, v))); }

// An RGBA colour as the lighting's int4: 0-255 per channel (can leave that range in lacc).
struct Int4 {
    int c[4];
};
// XF registers (material, ambient, light colour): R in bits 24-31 (VertexShaderManager:
// materials[i][0] = (data >> 24) & 0xFF; lights: color[3] of the little-endian word).
Int4 from_register(std::uint32_t w) {
    return {{static_cast<int>(w >> 24 & 0xFF), static_cast<int>(w >> 16 & 0xFF), static_cast<int>(w >> 8 & 0xFF),
             static_cast<int>(w & 0xFF)}};
}
// A vertex colour, 0xAABBGGRR. round(base_color * 255) of the shader is the byte itself.
Int4 from_vertex(std::uint32_t c) {
    return {{static_cast<int>(c & 0xFF), static_cast<int>(c >> 8 & 0xFF), static_cast<int>(c >> 16 & 0xFF),
             static_cast<int>(c >> 24)}};
}

// A light as VertexShaderManager::SetConstants uploads it (XF 0x600 + 16 i: words 3 colour,
// 4-6 cosatt, 7-9 distatt, 10-12 position, 13-15 direction).
struct Light {
    Int4 color;
    Vec3 cosatt, distatt, pos, dir;
};
Light light(const State& s, unsigned i) {
    const auto base = static_cast<std::uint16_t>(0x600 + 16 * i);
    const auto v3 = [&](unsigned at) {
        return Vec3{s.xf_float(static_cast<std::uint16_t>(base + at)), s.xf_float(static_cast<std::uint16_t>(base + at + 1)),
                    s.xf_float(static_cast<std::uint16_t>(base + at + 2))};
    };
    Light l{from_register(s.xf(static_cast<std::uint16_t>(base + 3))), v3(4), v3(7), v3(10), v3(13)};
    // "dist attenuation, make sure not equal to 0!!!"
    if (std::fabs(l.distatt.x) < 0.00001f && std::fabs(l.distatt.y) < 0.00001f && std::fabs(l.distatt.z) < 0.00001f) {
        l.distatt.x = 0.00001f;
    }
    // The direction, normalized in double, NaN -> 0 and inf -> +-1 ("sanitize").
    const double norm = 1.0 / std::sqrt(double{l.dir.x} * l.dir.x + double{l.dir.y} * l.dir.y + double{l.dir.z} * l.dir.z);
    const auto sanitize = [](double d) {
        const auto f = static_cast<float>(d);
        if (std::isnan(f)) return 0.0f;
        if (std::isinf(f)) return f > 0 ? 1.0f : -1.0f;
        return f;
    };
    l.dir = {sanitize(l.dir.x * norm), sanitize(l.dir.y * norm), sanitize(l.dir.z * norm)};
    return l;
}

std::string hex(unsigned v) {
    char buf[16];
    std::snprintf(buf, sizeof buf, "0x%X", v);
    return buf;
}

// GenerateLightShader: the factor k such that lacc += round(k * light colour).
float light_factor(const LitChannel& ch, std::uint16_t reg, const Light& l, Vec3 pos, Vec3 n) {
    Vec3 ldir;
    float attn = 1.0f;
    switch (ch.atten_func) {
        case 0:  // none
        case 2:  // dir
        {
            const Vec3 d = l.pos - pos;
            // "if (length(ldir) == 0.0) ldir = _normal": a light exactly at the vertex.
            ldir = dot(d, d) == 0.0f ? n : normalize(d);
            attn = 1.0f;
            break;
        }
        case 1:  // spec
        {
            ldir = normalize(l.pos - pos);
            attn = dot(n, ldir) >= 0.0f ? std::max(0.0f, dot(n, l.dir)) : 0.0f;
            const Vec3 dist_att = ch.diffuse_func == 0 ? l.distatt : normalize(l.distatt);
            const Vec3 powers{1.0f, attn, attn * attn};
            attn = std::max(0.0f, dot(l.cosatt, powers)) / dot(dist_att, powers);
            break;
        }
        default:  // 3: spot
        {
            ldir = l.pos - pos;
            const float dist2 = dot(ldir, ldir);
            const float dist = std::sqrt(dist2);
            ldir = scale(ldir, 1.0f / dist);
            attn = std::max(0.0f, dot(ldir, l.dir));
            attn = std::max(0.0f, l.cosatt.x + l.cosatt.y * attn + l.cosatt.z * attn * attn) /
                   dot(l.distatt, Vec3{1.0f, dist, dist2});
            break;
        }
    }
    switch (ch.diffuse_func) {
        case 0: return attn;
        case 1: return attn * dot(ldir, n);
        case 2: return attn * std::max(0.0f, dot(ldir, n));
        default: throw GxError("XF " + hex(reg) + ": diffuse function 3 is not defined", reg);
    }
}

// The shader's round(): to nearest, ties to even (Direct3D's round_ne; GLSL leaves ties to the
// implementation).
int round_int(float v) { return static_cast<int>(std::nearbyint(v)); }

using Lights = std::array<Light, 8>;

// VertexShaderGen's EmbossMap: how far a bump map's second reading moves, the direction to the
// light in the vertex's tangent space. The tangent and binormal are turned but not normalized.
Vec3 emboss_offset(const State& s, const LoadedVertex& v, Vec3 light_position, Vec3 pos) {
    const auto nm = s.normal_matrix(v.pos_matrix);
    const auto turned = [&](const float* a) {
        return Vec3{nm[0] * a[0] + nm[1] * a[1] + nm[2] * a[2], nm[3] * a[0] + nm[4] * a[1] + nm[5] * a[2],
                    nm[6] * a[0] + nm[7] * a[1] + nm[8] * a[2]};
    };
    const Vec3 d = light_position - pos;
    if (dot(d, d) == 0.0f) return {};
    const Vec3 to_light = normalize(d);
    return {dot(to_light, turned(v.tangent)), dot(to_light, turned(v.binormal)), 0.0f};
}

// GenerateLightingShaderHeader's dolphin_calculate_lighting_chn<j>: the lit colour, 0-1.
struct Channel {
    LitChannel color, alpha;
    Int4 material, ambient;
};

std::array<float, 4> lit_color(const Channel& channel, const Lights& lights, unsigned j, Int4 base, Vec3 pos,
                               Vec3 normal) {
    const auto& [color, alpha, material, ambient] = channel;
    Int4 mat{}, lacc{};
    for (int c = 0; c < 3; ++c) {
        mat.c[c] = color.mat_from_vertex ? base.c[c] : material.c[c];
        lacc.c[c] = color.lighting ? (color.amb_from_vertex ? base.c[c] : ambient.c[c]) : 255;
    }
    mat.c[3] = alpha.mat_from_vertex ? base.c[3] : material.c[3];
    lacc.c[3] = alpha.lighting ? (alpha.amb_from_vertex ? base.c[3] : ambient.c[3]) : 255;

    if (color.lighting) {
        const auto reg = static_cast<std::uint16_t>(0x100E + j);
        for (unsigned i = 0; i < 8; ++i) {
            if ((color.light_mask >> i & 1) == 0) continue;
            const Light& l = lights[i];
            const float k = light_factor(color, reg, l, pos, normal);
            for (int c = 0; c < 3; ++c) lacc.c[c] += round_int(k * static_cast<float>(l.color.c[c]));
        }
    }
    if (alpha.lighting) {
        const auto reg = static_cast<std::uint16_t>(0x1010 + j);
        for (unsigned i = 0; i < 8; ++i) {
            if ((alpha.light_mask >> i & 1) == 0) continue;
            const Light& l = lights[i];
            lacc.c[3] += round_int(light_factor(alpha, reg, l, pos, normal) * static_cast<float>(l.color.c[3]));
        }
    }
    std::array<float, 4> out{};
    for (int c = 0; c < 4; ++c) {
        const int a = std::clamp(lacc.c[c], 0, 255);
        out[static_cast<std::size_t>(c)] = static_cast<float>((mat.c[c] * (a + (a >> 7))) >> 8) / 255.0f;
    }
    return out;
}

// XF state is constant during a draw, but vertices may select different matrices.
struct PositionTransform {
    unsigned index = 64;
#if defined(_M_X64) || defined(__SSE2__)
    __m128 x, y, z, translation;
#else
    std::array<float, 12> m;
#endif

    Vec3 apply(const State& s, unsigned row, Vec3 v) {
        row &= 63;
        if (index != row) {
            index = row;
#if defined(_M_X64) || defined(__SSE2__)
            const auto matrix = s.position_matrix(row);
            x = _mm_loadu_ps(matrix.data());
            y = _mm_loadu_ps(matrix.data() + 4);
            z = _mm_loadu_ps(matrix.data() + 8);
            translation = _mm_setzero_ps();
            _MM_TRANSPOSE4_PS(x, y, z, translation);
#else
            m = s.position_matrix(row);
#endif
        }
#if defined(_M_X64) || defined(__SSE2__)
        // One output coordinate per lane, preserving the scalar accumulation order.
        auto p = _mm_add_ps(_mm_mul_ps(x, _mm_set1_ps(v.x)), _mm_mul_ps(y, _mm_set1_ps(v.y)));
        p = _mm_add_ps(p, _mm_mul_ps(z, _mm_set1_ps(v.z)));
        float result[4];
        _mm_storeu_ps(result, _mm_add_ps(p, translation));
        return {result[0], result[1], result[2]};
#else
        return {m[0] * v.x + m[1] * v.y + m[2] * v.z + m[3], m[4] * v.x + m[5] * v.y + m[6] * v.z + m[7],
                m[8] * v.x + m[9] * v.y + m[10] * v.z + m[11]};
#endif
    }
};

}  // namespace

std::vector<ClipVertex> transform_scalar(const State& s, std::span<const LoadedVertex> vertices,
                                         std::vector<ClipVertex> out) {
    out.clear();
    out.reserve(vertices.size());

    const Projection proj = s.projection();
    const Viewport vp = s.viewport();
    // VertexShaderManager: pixel_center_correction = 7/12 - 1/2, scaled by the pixel size
    // 2 / (2 wd) and 2 / (2 ht); the vertex shader mirrors by sign(pcc * (1, -1)).
    const float pcc = 7.0f / 12.0f - 0.5f;
    const float pcc_x = pcc * (2.0f / (2.0f * vp.wd)), pcc_y = pcc * (2.0f / (2.0f * vp.ht));
    const auto sign = [](float v) { return v > 0 ? 1.0f : v < 0 ? -1.0f : 0.0f; };
    const float sign_x = sign(pcc_x), sign_y = sign(-pcc_y);
    const bool reversed_depth = vp.z_range < 0;

    const unsigned num_chans = std::min(s.num_color_channels(), 2u);
    const unsigned num_tex_gens = s.num_tex_gens();
    if (num_tex_gens > 8) {
        throw GxError("XF 0x103F: more than eight texture generators", 0x103F);
    }
    const bool dual_tex = s.dual_tex();
    std::array<TexGen, 8> generators;
    // A channel is lit only when read by TEV or a texture generator.
    bool needs[2] = {num_chans >= 1, num_chans >= 2};
    for (unsigned i = 0; i < num_tex_gens; ++i) {
        generators[i] = s.tex_gen(i);
        const std::uint8_t type = generators[i].type;
        if (type == 2) needs[0] = true;
        if (type == 3) needs[1] = true;
    }

    Channel channels[2];
    unsigned mask = 0;
    for (unsigned j = 0; j < 2; ++j) {
        if (!needs[j]) continue;
        channels[j] = {s.color_channel(j), s.alpha_channel(j), from_register(s.material_color(j)),
                       from_register(s.ambient_color(j))};
        if (channels[j].color.lighting) mask |= channels[j].color.light_mask;
        if (channels[j].alpha.lighting) mask |= channels[j].alpha.light_mask;
    }
    Lights lights;
    for (unsigned i = 0; i < 8; ++i) {
        if (mask & (1u << i)) lights[i] = light(s, i);
    }
    PositionTransform position;
    const auto& cached_normal = s.last_normal();
    const bool has_cached_normal = cached_normal != std::array<float, 3>{};
    for (const LoadedVertex& v : vertices) {
        ClipVertex o{};

        // WriteVertexBody: position and normal.
        const Vec3 raw{v.pos[0], v.pos[1], v.pos[2]};
        const Vec3 p = position.apply(s, v.pos_matrix, raw);
        Vec3 n;
        if (mask && (v.has_normal || has_cached_normal)) {
            const auto nm = s.normal_matrix(v.pos_matrix);
            const float* rn = v.has_normal ? v.normal : cached_normal.data();
            const Vec3 transformed{nm[0] * rn[0] + nm[1] * rn[1] + nm[2] * rn[2],
                                   nm[3] * rn[0] + nm[4] * rn[1] + nm[5] * rn[2],
                                   nm[6] * rn[0] + nm[7] * rn[1] + nm[8] * rn[2]};
            const float length2 = dot(transformed, transformed);
            if (length2 > 0.0f) n = scale(transformed, 1.0f / std::sqrt(length2));
        }

        // LoadProjectionMatrix.
        const auto& r = proj.raw;
        float cx, cy, cz, cw;
        if (proj.orthographic) {
            cx = r[0] * p.x + r[1];
            cy = r[2] * p.y + r[3];
            cz = r[4] * p.z + r[5];
            cw = 1.0f;
        } else {
            cx = r[0] * p.x + r[1] * p.z;
            cy = r[2] * p.y + r[3] * p.z;
            cz = r[4] * p.z + r[5];
            cw = -p.z;
        }
        // To Direct3D (see the header): Dolphin's xy correction, and z for the depth range.
        o.pos[0] = cx * sign_x - cw * pcc_x;
        o.pos[1] = cy * sign_y - cw * pcc_y;
        o.pos[2] = reversed_depth ? -cz : cz + cw;
        o.pos[3] = cw;

        // GenerateVertexShaderCode: the input colours (missing_color_value = white, which the
        // loader gives for an absent channel).
        const bool has0 = (v.color_mask & 1) != 0, has1 = (v.color_mask & 2) != 0;
        const std::uint32_t in0 = has0 ? v.color[0] : has1 ? v.color[1] : 0xFFFFFFFFu;
        const std::uint32_t in1 = has0 && has1 ? v.color[1] : 0xFFFFFFFFu;
        const std::array<float, 4> lit0 = needs[0] ? lit_color(channels[0], lights, 0, from_vertex(in0), p, n) : std::array<float, 4>{};
        const std::array<float, 4> lit1 = needs[1] ? lit_color(channels[1], lights, 1, from_vertex(in1), p, n) : std::array<float, 4>{};
        for (int c = 0; c < 4; ++c) {
            o.color[0][c] = num_chans >= 1 ? lit0[static_cast<std::size_t>(c)] : 0.0f;
            o.color[1][c] = num_chans >= 2 ? lit1[static_cast<std::size_t>(c)] : 0.0f;
        }

        // Texture coordinates.
        for (unsigned i = 0; i < num_tex_gens; ++i) {
            const TexGen& g = generators[i];
            const auto reg = static_cast<std::uint16_t>(0x1040 + i);
            if (g.type == 1) {
                const Vec3 offset = emboss_offset(s, v, light(s, g.emboss_light).pos, p);
                o.tex[i][0] = o.tex[g.emboss_source][0] + offset.x;
                o.tex[i][1] = o.tex[g.emboss_source][1] + offset.y;
                o.tex[i][2] = o.tex[g.emboss_source][2] + offset.z;
                continue;
            }
            if (g.type == 2 || g.type == 3) {
                const auto& lit = g.type == 2 ? lit0 : lit1;
                o.tex[i][0] = lit[0];
                o.tex[i][1] = lit[1];
                o.tex[i][2] = 1.0f;
                continue;
            }
            if (g.type != 0) throw GxError("XF " + hex(reg) + ": undefined texgen type", reg);
            // The source row (GenerateVertexShaderCode), coord = (0, 0, 1, 1) by default.
            float coord[4] = {0, 0, 1, 1};
            switch (g.source_row) {
                case 0: coord[0] = raw.x, coord[1] = raw.y, coord[2] = raw.z; break;
                case 1:
                    if (v.has_normal) coord[0] = v.normal[0], coord[1] = v.normal[1], coord[2] = v.normal[2];
                    break;
                case 2:
                    throw GxError("XF " + hex(reg) + ": a regular texgen from the colour row is not defined", reg);
                case 3:
                    if (v.has_normal) coord[0] = v.tangent[0], coord[1] = v.tangent[1], coord[2] = v.tangent[2];
                    break;
                case 4:
                    if (v.has_normal) coord[0] = v.binormal[0], coord[1] = v.binormal[1], coord[2] = v.binormal[2];
                    break;
                default:
                    if (g.source_row > 12) {
                        throw GxError("XF " + hex(reg) + ": texgen source row " + std::to_string(g.source_row) +
                                          " is not defined",
                                      reg);
                    }
                    // An absent texture coordinate reads (0, 0), as the default coord.
                    coord[0] = v.tex[g.source_row - 5][0];
                    coord[1] = v.tex[g.source_row - 5][1];
                    break;
            }
            if (!g.abc1) coord[2] = 1.0f;
            for (int c = 0; c < 3; ++c)
                if (std::isnan(coord[c])) coord[c] = 1.0f;

            // WriteTexCoordTransforms.
            const auto m = s.position_matrix(v.tex_matrix[i]);
            const auto row = [&](int k) {
                return coord[0] * m[static_cast<std::size_t>(4 * k)] + coord[1] * m[static_cast<std::size_t>(4 * k + 1)] +
                       coord[2] * m[static_cast<std::size_t>(4 * k + 2)] + coord[3] * m[static_cast<std::size_t>(4 * k + 3)];
            };
            Vec3 t{row(0), row(1), g.stq ? row(2) : 1.0f};
            if (dual_tex) {
                const PostTexGen post = s.post_tex_gen(i);
                if (post.normalize) t = normalize(t);
                // Rows index, index + 1, index + 2, each & 0x3F.
                const auto prow = [&](unsigned k) {
                    const auto at = static_cast<std::uint16_t>(0x500 + ((post.index + k) & 0x3F) * 4);
                    return s.xf_float(at) * t.x + s.xf_float(static_cast<std::uint16_t>(at + 1)) * t.y +
                           s.xf_float(static_cast<std::uint16_t>(at + 2)) * t.z + s.xf_float(static_cast<std::uint16_t>(at + 3));
                };
                t = Vec3{prow(0), prow(1), prow(2)};
            }
            if (t.z == 0.0f) {
                t.x = std::clamp(t.x / 2.0f, -1.0f, 1.0f);
                t.y = std::clamp(t.y / 2.0f, -1.0f, 1.0f);
            }
            o.tex[i][0] = t.x;
            o.tex[i][1] = t.y;
            o.tex[i][2] = t.z;
        }
        out.push_back(o);
    }
    return out;
}

#if defined(_M_X64) || defined(__SSE2__)
namespace {

// A matrix by columns, so one output component per lane. Sums keep transform_scalar()'s order.
struct Columns {
    __m128 c[4];

    // Rows of four words at these addresses, the fourth lane 0.
    static Columns rows(const State& s, unsigned a, unsigned b, unsigned c) {
        const auto row = [&](unsigned at) {
            return _mm_castsi128_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(s.xf_words() + at)));
        };
        auto r0 = row(a), r1 = row(b), r2 = row(c), r3 = _mm_setzero_ps();
        _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
        return {{r0, r1, r2, r3}};
    }
    // The 3x3 part for (x, y, z, *).
    __m128 rotate(__m128 v) const {
        const auto x = _mm_shuffle_ps(v, v, 0x00), y = _mm_shuffle_ps(v, v, 0x55), z = _mm_shuffle_ps(v, v, 0xAA);
        return _mm_add_ps(_mm_add_ps(_mm_mul_ps(c[0], x), _mm_mul_ps(c[1], y)), _mm_mul_ps(c[2], z));
    }
    __m128 apply(__m128 v) const { return _mm_add_ps(rotate(v), c[3]); }
};

__m128 load3(const float* p) {
    return _mm_movelh_ps(_mm_castpd_ps(_mm_load_sd(reinterpret_cast<const double*>(p))), _mm_load_ss(p + 2));
}
float lane(__m128 v, int i) {
    switch (i) {
        case 0: return _mm_cvtss_f32(v);
        case 1: return _mm_cvtss_f32(_mm_shuffle_ps(v, v, 0x55));
        default: return _mm_cvtss_f32(_mm_movehl_ps(v, v));
    }
}
Vec3 vec3(__m128 v) { return {lane(v, 0), lane(v, 1), lane(v, 2)}; }
float length2(__m128 v) {
    const auto q = _mm_mul_ps(v, v);
    return lane(q, 0) + lane(q, 1) + lane(q, 2);
}
__m128i ints(Int4 v) { return _mm_loadu_si128(reinterpret_cast<const __m128i*>(v.c)); }
__m128i pick(__m128i mask, __m128i yes, __m128i no) { return _mm_or_si128(_mm_and_si128(mask, yes), _mm_andnot_si128(mask, no)); }

// lit_color() for a whole colour.
struct LitVector {
    LitChannel color, alpha;
    std::uint16_t color_reg, alpha_reg;
    __m128i material, material_mask;  // mask: from the vertex
    __m128i start, start_mask;        // the light before any light source; likewise

    LitVector() = default;
    LitVector(const Channel& ch, unsigned j)
        : color(ch.color), alpha(ch.alpha), color_reg(static_cast<std::uint16_t>(0x100E + j)),
          alpha_reg(static_cast<std::uint16_t>(0x1010 + j)), material(ints(ch.material)) {
        const auto mask = [](bool rgb, bool a) { return _mm_setr_epi32(-int{rgb}, -int{rgb}, -int{rgb}, -int{a}); };
        material_mask = mask(color.mat_from_vertex, alpha.mat_from_vertex);
        start = pick(mask(color.lighting, alpha.lighting), ints(ch.ambient), _mm_set1_epi32(255));
        start_mask = mask(color.lighting && color.amb_from_vertex, alpha.lighting && alpha.amb_from_vertex);
    }

    __m128 shade(const Lights& lights, const std::array<__m128, 8>& colors, std::uint32_t vertex, Vec3 pos, Vec3 normal) const {
        const auto zero = _mm_setzero_si128();
        const auto base = _mm_unpacklo_epi16(_mm_unpacklo_epi8(_mm_cvtsi32_si128(static_cast<int>(vertex)), zero), zero);
        const auto mat = pick(material_mask, base, material);
        auto light = pick(start_mask, base, start);
        if (color.lighting) {
            const auto rgb = _mm_setr_epi32(-1, -1, -1, 0);
            for (unsigned left = color.light_mask; left; left &= left - 1) {
                const auto i = static_cast<std::size_t>(std::countr_zero(left));
                const auto k = _mm_set1_ps(light_factor(color, color_reg, lights[i], pos, normal));
                light = _mm_add_epi32(light, _mm_and_si128(rgb, _mm_cvtps_epi32(_mm_mul_ps(k, colors[i]))));
            }
        }
        if (alpha.lighting) {
            const auto a = _mm_setr_epi32(0, 0, 0, -1);
            for (unsigned left = alpha.light_mask; left; left &= left - 1) {
                const auto i = static_cast<std::size_t>(std::countr_zero(left));
                const auto k = _mm_set1_ps(light_factor(alpha, alpha_reg, lights[i], pos, normal));
                light = _mm_add_epi32(light, _mm_and_si128(a, _mm_cvtps_epi32(_mm_mul_ps(k, colors[i]))));
            }
        }
        // Clamped to a byte by the two packs, then products under 2^16.
        const auto l = _mm_unpacklo_epi8(_mm_packus_epi16(_mm_packs_epi32(light, light), zero), zero);
        const auto factor = _mm_add_epi16(l, _mm_srli_epi16(l, 7));
        const auto product = _mm_srli_epi16(_mm_mullo_epi16(_mm_packs_epi32(mat, mat), factor), 8);
        return _mm_div_ps(_mm_cvtepi32_ps(_mm_unpacklo_epi16(product, zero)), _mm_set1_ps(255.0f));
    }
};

struct Generator {
    std::uint8_t type = 0;
    std::uint8_t row = 0;
    std::uint8_t emboss_source = 0;
    Vec3 emboss_light;  // its position
    bool stq = false, abc1 = false, normalized = false;
    Columns post;
    unsigned index = 64;  // of the texture matrix in `matrix`
    Columns matrix;
};

void check(const TexGen& g, unsigned i) {
    const auto reg = static_cast<std::uint16_t>(0x1040 + i);
    if (g.type >= 1 && g.type <= 3) return;
    if (g.type != 0) throw GxError("XF " + hex(reg) + ": undefined texgen type", reg);
    if (g.source_row == 2) throw GxError("XF " + hex(reg) + ": a regular texgen from the colour row is not defined", reg);
    if (g.source_row > 12)
        throw GxError("XF " + hex(reg) + ": texgen source row " + std::to_string(g.source_row) + " is not defined", reg);
}

}  // namespace

std::vector<ClipVertex> transform(const State& s, std::span<const LoadedVertex> vertices, std::vector<ClipVertex> out) {
    const unsigned num_tex_gens = s.num_tex_gens();
    if (num_tex_gens > 8) throw GxError("XF 0x103F: more than eight texture generators", 0x103F);
    // Every byte is written below: only what is new needs constructing.
    out.resize(vertices.size());
    if (vertices.empty()) return out;

    // As in transform_scalar().
    const Projection proj = s.projection();
    const Viewport vp = s.viewport();
    const float pcc = 7.0f / 12.0f - 0.5f;
    const float pcc_x = pcc * (2.0f / (2.0f * vp.wd)), pcc_y = pcc * (2.0f / (2.0f * vp.ht));
    const auto sign = [](float v) { return v > 0 ? 1.0f : v < 0 ? -1.0f : 0.0f; };
    const float sign_x = sign(pcc_x), sign_y = sign(-pcc_y);
    const bool reversed_depth = vp.z_range < 0;

    const unsigned num_chans = std::min(s.num_color_channels(), 2u);
    bool needs[2] = {num_chans >= 1, num_chans >= 2};
    std::array<Generator, 8> generators;
    for (unsigned i = 0; i < num_tex_gens; ++i) {
        const auto g = s.tex_gen(i);
        check(g, i);
        auto& to = generators[i];
        to.type = g.type;
        to.row = g.source_row;
        if (g.type == 1) to.emboss_source = g.emboss_source, to.emboss_light = light(s, g.emboss_light).pos;
        to.stq = g.stq;
        to.abc1 = g.abc1;
        if (g.type == 2) needs[0] = true;
        if (g.type == 3) needs[1] = true;
        if (s.dual_tex()) {
            const auto post = s.post_tex_gen(i);
            const auto row = [&](unsigned k) { return 0x500 + ((post.index + k) & 0x3F) * 4; };
            to.normalized = post.normalize;
            to.post = Columns::rows(s, row(0), row(1), row(2));
        }
    }
    const bool dual_tex = s.dual_tex();

    LitVector channels[2];
    unsigned mask = 0;
    for (unsigned j = 0; j < 2; ++j) {
        if (!needs[j]) continue;
        const Channel ch{s.color_channel(j), s.alpha_channel(j), from_register(s.material_color(j)),
                         from_register(s.ambient_color(j))};
        channels[j] = {ch, j};
        if (ch.color.lighting) mask |= ch.color.light_mask;
        if (ch.alpha.lighting) mask |= ch.alpha.light_mask;
    }
    Lights lights;
    std::array<__m128, 8> light_colors;
    for (unsigned i = 0; i < 8; ++i) {
        if (!(mask & (1u << i))) continue;
        lights[i] = light(s, i);
        light_colors[i] = _mm_cvtepi32_ps(ints(lights[i].color));
    }

    unsigned position_index = 64, normal_index = 64;
    Columns position, normal_matrix;
    const auto& cached_normal = s.last_normal();
    const bool has_cached_normal = cached_normal != std::array<float, 3>{};
    const auto one = _mm_set1_ps(1.0f);
    const auto third = _mm_castsi128_ps(_mm_setr_epi32(0, 0, -1, 0));
    const auto third_one = _mm_and_ps(third, one);
    const auto first3 = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));

    ClipVertex* to = out.data();
    for (const LoadedVertex& v : vertices) {
        auto& o = *to++;
        if (position_index != (v.pos_matrix & 63u)) {
            position_index = v.pos_matrix & 63u;
            const auto at = position_index * 4;
            position = Columns::rows(s, at, at + 4, at + 8);
        }
        const auto p = vec3(position.apply(load3(v.pos)));
        Vec3 n;
        if (mask && (v.has_normal || has_cached_normal)) {
            if (normal_index != (v.pos_matrix & 31u)) {
                normal_index = v.pos_matrix & 31u;
                const auto at = 0x400 + normal_index * 3;
                normal_matrix = Columns::rows(s, at, at + 3, at + 6);  // rotate() leaves the fourth words out
            }
            const auto turned = normal_matrix.rotate(load3(v.has_normal ? v.normal : cached_normal.data()));
            const float l2 = length2(turned);
            if (l2 > 0.0f) n = vec3(_mm_mul_ps(turned, _mm_set1_ps(1.0f / std::sqrt(l2))));
        }

        const auto& r = proj.raw;
        float cx, cy, cw;
        const float cz = r[4] * p.z + r[5];
        if (proj.orthographic) {
            cx = r[0] * p.x + r[1];
            cy = r[2] * p.y + r[3];
            cw = 1.0f;
        } else {
            cx = r[0] * p.x + r[1] * p.z;
            cy = r[2] * p.y + r[3] * p.z;
            cw = -p.z;
        }
        o.pos[0] = cx * sign_x - cw * pcc_x;
        o.pos[1] = cy * sign_y - cw * pcc_y;
        o.pos[2] = reversed_depth ? -cz : cz + cw;
        o.pos[3] = cw;

        const bool has0 = (v.color_mask & 1) != 0, has1 = (v.color_mask & 2) != 0;
        const std::uint32_t in0 = has0 ? v.color[0] : has1 ? v.color[1] : 0xFFFFFFFFu;
        const std::uint32_t in1 = has0 && has1 ? v.color[1] : 0xFFFFFFFFu;
        const auto lit0 = needs[0] ? channels[0].shade(lights, light_colors, in0, p, n) : _mm_setzero_ps();
        const auto lit1 = needs[1] ? channels[1].shade(lights, light_colors, in1, p, n) : _mm_setzero_ps();
        _mm_storeu_ps(o.color[0], num_chans >= 1 ? lit0 : _mm_setzero_ps());
        _mm_storeu_ps(o.color[1], num_chans >= 2 ? lit1 : _mm_setzero_ps());

        auto* tex = &o.tex[0][0];
        static_assert(sizeof(o.tex) == 96);
        for (int k = 0; k < 24; k += 4) _mm_storeu_ps(tex + k, _mm_setzero_ps());
        for (unsigned i = 0; i < num_tex_gens; ++i) {
            auto& g = generators[i];
            __m128 t;
            if (g.type == 1) {
                const Vec3 offset = emboss_offset(s, v, g.emboss_light, p);
                t = _mm_add_ps(load3(tex + 3 * g.emboss_source), _mm_setr_ps(offset.x, offset.y, 0.0f, 0.0f));
            } else if (g.type != 0) {
                t = _mm_or_ps(_mm_andnot_ps(third, _mm_and_ps(first3, g.type == 2 ? lit0 : lit1)), third_one);
            } else {
                __m128 coord;
                if (g.row >= 5) {
                    coord = _mm_movelh_ps(_mm_castpd_ps(_mm_load_sd(reinterpret_cast<const double*>(v.tex[g.row - 5]))), one);
                } else {
                    const float* const normal = g.row == 3 ? v.tangent : g.row == 4 ? v.binormal : v.normal;
                    coord = g.row == 0 ? load3(v.pos) : v.has_normal ? load3(normal) : third_one;
                    if (!g.abc1) coord = _mm_or_ps(_mm_andnot_ps(third, coord), third_one);
                }
                const auto nan = _mm_cmpunord_ps(coord, coord);
                coord = _mm_or_ps(_mm_andnot_ps(nan, coord), _mm_and_ps(nan, one));
                const auto index = v.tex_matrix[i] & 63u;
                if (g.index != index) {
                    g.index = index;
                    g.matrix = Columns::rows(s, index * 4, index * 4 + 4, index * 4 + 8);
                }
                t = g.matrix.apply(coord);
                if (!g.stq) t = _mm_or_ps(_mm_andnot_ps(third, t), third_one);
                if (dual_tex) {
                    if (g.normalized) t = _mm_mul_ps(t, _mm_set1_ps(1.0f / std::sqrt(length2(t))));
                    t = g.post.apply(t);
                }
                if (lane(t, 2) == 0.0f) {
                    t = _mm_setr_ps(std::clamp(lane(t, 0) / 2.0f, -1.0f, 1.0f), std::clamp(lane(t, 1) / 2.0f, -1.0f, 1.0f),
                                    lane(t, 2), 0.0f);
                }
            }
            _mm_storel_pi(reinterpret_cast<__m64*>(tex + 3 * i), t);
            _mm_store_ss(tex + 3 * i + 2, _mm_movehl_ps(t, t));
        }
    }
    return out;
}
#else
std::vector<ClipVertex> transform(const State& s, std::span<const LoadedVertex> vertices, std::vector<ClipVertex> out) {
    return transform_scalar(s, vertices, std::move(out));
}
#endif

}  // namespace ezy::gc::gx
