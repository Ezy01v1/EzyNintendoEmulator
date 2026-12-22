#include "gc/gx/transform.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>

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

std::vector<ClipVertex> transform(const State& s, std::span<const LoadedVertex> vertices,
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
            if (g.type == 1) throw GxError("XF " + hex(reg) + ": the emboss (bump map) texgen is not implemented", reg);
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
                case 4:
                    throw GxError("XF " + hex(reg) + ": a texgen from the binormal/tangent row is not implemented", reg);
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

}  // namespace ezy::gc::gx
