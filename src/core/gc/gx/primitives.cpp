#include "gc/gx/primitives.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

#include "gc/gx/vertex_loader.hpp"

// Keep the determinant's products as written, so a degenerate triangle cancels to exactly 0
// (Dolphin's CPUCull.cpp turns off contraction for the same reason).
#ifdef _MSC_VER
#pragma fp_contract(off)
#endif

namespace ezy::gc::gx {

namespace {

// Clipper.cpp IsBackface's normalZDir: > 0 when the triangle runs counter-clockwise in clip
// space with y up (Direct3D's, and the GameCube's when ht < 0).
float winding(const ClipVertex& a, const ClipVertex& b, const ClipVertex& c) {
    const float x0 = a.pos[0], y0 = a.pos[1], w0 = a.pos[3];
    const float x1 = b.pos[0], y1 = b.pos[1], w1 = b.pos[3];
    const float x2 = c.pos[0], y2 = c.pos[1], w2 = c.pos[3];
    return (x0 * w2 - x2 * w0) * y1 + (x2 * y0 - x0 * y2) * w1 + (y2 * w0 - y0 * w2) * x1;
}

struct Assembler {
    std::span<const ClipVertex> in;
    CullMode cull;
    std::vector<std::uint32_t> out;
    std::uint32_t base = 0;  // of in[0]

    void triangle(std::size_t a, std::size_t b, std::size_t c) {
        if (cull == CullMode::All) return;
        if (cull != CullMode::None) {
            const bool back = winding(in[a], in[b], in[c]) > 0.0f;
            // Clipper.cpp ProcessTriangle: cull mode back drops these, front drops the others.
            if ((cull == CullMode::Back) == back) return;
        }
        const auto index = [&](std::size_t i) { return base + static_cast<std::uint32_t>(i); };
        out.insert(out.end(), {index(a), index(b), index(c)});
    }
    void reserve(std::size_t more) {
        if (out.capacity() - out.size() < more) out.reserve(std::max(out.size() + more, 2 * out.capacity()));
    }
};

void append(Assembler& as, std::uint8_t primitive) {
    const std::size_t n = as.in.size();
    switch (static_cast<Primitive>(primitive)) {
        case Primitive::Quads:
        case Primitive::Quads2: {
            // AddQuads.
            std::size_t i = 3;
            as.reserve(n / 4 * 6 + 3);
            for (; i < n; i += 4) {
                as.triangle(i - 3, i - 2, i - 1);
                as.triangle(i - 3, i - 1, i);
            }
            if (i == n) as.triangle(n - 3, n - 2, n - 1);  // three vertices left: one triangle
            break;
        }
        case Primitive::Triangles:
            as.reserve(n);
            for (std::size_t i = 2; i < n; i += 3) as.triangle(i - 2, i - 1, i);
            break;
        case Primitive::TriangleStrip: {
            // AddStrip: (i-2, i-1, i), then (i-2, i, i-1), alternating.
            if (n >= 3) as.reserve((n - 2) * 3);
            bool wind = false;
            for (std::size_t i = 2; i < n; ++i) {
                as.triangle(i - 2, wind ? i : i - 1, wind ? i - 1 : i);
                wind = !wind;
            }
            break;
        }
        case Primitive::TriangleFan:
            // AddFan.
            if (n >= 3) as.reserve((n - 2) * 3);
            for (std::size_t i = 2; i < n; ++i) as.triangle(0, i - 1, i);
            break;
        case Primitive::Lines:
        case Primitive::LineStrip:
        case Primitive::Points:
            throw GxError(std::string(static_cast<Primitive>(primitive) == Primitive::Points ? "points" : "lines") +
                              " (primitive " + std::to_string(primitive) + ") are not triangles yet",
                          primitive);
        default:
            throw GxError("primitive type " + std::to_string(primitive) + " does not exist", primitive);
    }
}

}  // namespace

bool widen(const LineStyle& style, std::vector<PrimitiveRange>& ranges, std::vector<ClipVertex>& vertices) {
    const auto wide = [](const PrimitiveRange& range) { return range.primitive >= static_cast<std::uint8_t>(Primitive::Lines); };
    if (std::ranges::none_of(ranges, wide)) return false;
    std::vector<ClipVertex> out;
    // Two triangles between a and b, each moved to both sides by `x`, `y` of the screen (-1..1).
    const auto grow = [](std::vector<ClipVertex>& to, const LineStyle::Size& size, const ClipVertex& v, float x, float y,
                         float u, float t) {
        auto& o = to.emplace_back(v);
        o.pos[0] += x * v.pos[3];
        o.pos[1] += y * v.pos[3];
        for (unsigned i = 0; i < 8; ++i) {
            if ((size.coordinates >> i & 1) == 0) continue;
            o.tex[i][0] += u * size.texture;
            o.tex[i][1] += t * size.texture;
        }
    };
    const auto line = [&](const ClipVertex& a, const ClipVertex& b) {
        const float dx = std::abs(b.pos[0] / b.pos[3] - a.pos[0] / a.pos[3]) * style.width;
        const float dy = std::abs(b.pos[1] / b.pos[3] - a.pos[1] / a.pos[3]) * style.height;
        const float x = dy > dx ? style.line.pixels / style.width : 0.0f;
        const float y = dy > dx ? 0.0f : -style.line.pixels / style.height;
        for (const auto& [v, side] : {std::pair{&a, -1.0f}, {&a, 1.0f}, {&b, -1.0f}, {&b, -1.0f}, {&a, 1.0f}, {&b, 1.0f}})
            grow(out, style.line, *v, side * x, side * y, side > 0 ? 1.0f : 0.0f, 0.0f);
    };
    std::span<const ClipVertex> in = vertices;
    for (const auto& range : ranges) {
        if (range.count > in.size()) throw GxError("invalid primitive range", range.primitive);
        const auto part = in.first(range.count);
        in = in.subspan(range.count);
        switch (static_cast<Primitive>(range.primitive)) {
            case Primitive::Lines:
                for (std::size_t i = 1; i < part.size(); i += 2) line(part[i - 1], part[i]);
                break;
            case Primitive::LineStrip:
                for (std::size_t i = 1; i < part.size(); ++i) line(part[i - 1], part[i]);
                break;
            case Primitive::Points:
                for (const auto& v : part) {
                    const float x = style.point.pixels / style.width, y = style.point.pixels / style.height;
                    for (const auto& [u, t] : {std::pair{0.0f, 0.0f}, {1.0f, 0.0f}, {0.0f, 1.0f}, {0.0f, 1.0f}, {1.0f, 0.0f}, {1.0f, 1.0f}})
                        grow(out, style.point, v, (2 * u - 1) * x, (1 - 2 * t) * y, u, t);
                }
                break;
            default: throw GxError("lines or points in a batch with triangles", range.primitive);
        }
    }
    vertices = std::move(out);
    ranges.assign(1, {static_cast<std::uint8_t>(Primitive::Triangles), vertices.size()});
    return true;
}

std::vector<ClipVertex> assemble(std::uint8_t primitive, std::span<const ClipVertex> vertices, CullMode cull) {
    const PrimitiveRange whole{primitive, vertices.size()};
    return assemble_batch({&whole, 1}, vertices, cull);
}

std::vector<ClipVertex> assemble_batch(std::span<const PrimitiveRange> ranges, std::span<const ClipVertex> vertices,
                                       CullMode cull, std::vector<ClipVertex> out) {
    out.clear();
    for (const auto i : assemble_indices(ranges, vertices, cull)) out.push_back(vertices[i]);
    return out;
}

std::vector<std::uint32_t> assemble_indices(std::span<const PrimitiveRange> ranges,
                                            std::span<const ClipVertex> vertices, CullMode cull,
                                            std::vector<std::uint32_t> out) {
    out.clear();
    Assembler as{{}, cull, std::move(out)};
    for (const auto& part : ranges) {
        if (part.count > vertices.size()) throw GxError("invalid primitive range", part.primitive);
        as.in = vertices.first(part.count);
        append(as, part.primitive);
        as.base += static_cast<std::uint32_t>(part.count);
        vertices = vertices.subspan(part.count);
    }
    if (!vertices.empty()) throw GxError("incomplete primitive ranges", 0);
    return std::move(as.out);
}

}  // namespace ezy::gc::gx
