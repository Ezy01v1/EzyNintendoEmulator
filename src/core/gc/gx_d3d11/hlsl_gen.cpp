#include "gc/gx_d3d11/hlsl_gen.hpp"

#include <d3dcompiler.h>
#include <wrl/client.h>

#include <cstdio>

#include "gc/gx/backend.hpp"

namespace ezy::gc::gx::d3d11 {

namespace {

// PixelShaderGen.cpp tables (Dolphin master, read 2026-12-02).
constexpr const char* kColorInputs[16] = {
    "prev.rgb", "prev.aaa", "c0.rgb", "c0.aaa", "c1.rgb", "c1.aaa", "c2.rgb", "c2.aaa", "textemp.rgb", "textemp.aaa",
    "rastemp.rgb", "rastemp.aaa", "int3(255, 255, 255)", "int3(128, 128, 128)", "konsttemp.rgb", "int3(0, 0, 0)"};
constexpr const char* kAlphaInputs[8] = {"prev.a", "c0.a", "c1.a", "c2.a", "textemp.a", "rastemp.a", "konsttemp.a", "0"};
constexpr const char* kColorOutputs[4] = {"prev.rgb", "c0.rgb", "c1.rgb", "c2.rgb"};
constexpr const char* kAlphaOutputs[4] = {"prev.a", "c0.a", "c1.a", "c2.a"};
constexpr const char* kFractions[8] = {"255", "223", "191", "159", "128", "96", "64", "32"};
constexpr char kSwizzle[4] = {'r', 'g', 'b', 'a'};

std::string konst_color(unsigned sel) {
    if (sel < 8) return std::string("int3(") + kFractions[sel] + ", " + kFractions[sel] + ", " + kFractions[sel] + ")";
    if (sel < 12) return "int3(0, 0, 0)";
    if (sel < 16) return "kcolors[" + std::to_string(sel - 12) + "].rgb";
    const std::string c(3, kSwizzle[(sel - 16) / 4]);
    return "kcolors[" + std::to_string((sel - 16) % 4) + "]." + c;
}
std::string konst_alpha(unsigned sel) {
    if (sel < 8) return kFractions[sel];
    if (sel < 16) return "0";
    return "kcolors[" + std::to_string((sel - 16) % 4) + "]." + kSwizzle[(sel - 16) / 4];
}
std::string swizzle(const std::array<std::uint8_t, 4>& swap) {
    std::string s;
    for (const auto c : swap) s += kSwizzle[c & 3];
    return s;
}

// WriteTevRegular for `c` ("rgb" or "a").
std::string regular(const std::string& c, std::uint32_t combiner) {
    const unsigned bias = combiner >> 16 & 3, op = combiner >> 18 & 1, scale = combiner >> 20 & 3;
    const char* bias_text = bias == 1 ? " + 128" : bias == 2 ? " - 128" : "";
    const char* left = scale == 1 ? " << 1" : scale == 2 ? " << 2" : "";
    const char* lerp_bias = scale == 3 ? "" : op == 0 ? " + 128" : " + 127";
    return "(((tevin_d." + c + bias_text + ")" + left + ") " + (op == 0 ? "+" : "-") + " (((((tevin_a." + c +
           " << 8) + (tevin_b." + c + " - tevin_a." + c + ") * (tevin_c." + c + " + (tevin_c." + c + " >> 7)))" +
           left + ")" + lerp_bias + ") >> 8))" + (scale == 3 ? " >> 1" : "");
}

// The compare stages of WriteStage: R8, GR16, BGR24 and per channel (RGB8 / A8).
std::string compare(bool alpha, std::uint32_t combiner) {
    const unsigned mode = combiner >> 20 & 3;
    const bool eq = (combiner >> 18 & 1) != 0;
    const char* op = eq ? " == " : " > ";
    const std::string result = alpha ? "tevin_c.a" : "tevin_c.rgb";
    const std::string zero = alpha ? "0" : "int3(0, 0, 0)";
    std::string test;
    switch (mode) {
        case 0: test = std::string("tevin_a.r") + op + "tevin_b.r"; break;
        case 1: test = std::string("dot(tevin_a.rgb, comp16)") + op + "dot(tevin_b.rgb, comp16)"; break;
        case 2: test = std::string("dot(tevin_a.rgb, comp24)") + op + "dot(tevin_b.rgb, comp24)"; break;
        default:
            if (alpha) {
                test = std::string("tevin_a.a") + op + "tevin_b.a";
            } else if (eq) {
                return "tevin_d.rgb + (int3(1, 1, 1) - sign(abs(tevin_a.rgb - tevin_b.rgb))) * tevin_c.rgb";
            } else {
                return "tevin_d.rgb + max(sign(tevin_a.rgb - tevin_b.rgb), int3(0, 0, 0)) * tevin_c.rgb";
            }
    }
    return (alpha ? "tevin_d.a + ((" : "tevin_d.rgb + ((") + test + ") ? " + result + " : " + zero + ")";
}

// WriteStage's indirect operation for TEV stage `n` (BP 0x10 + n in `cmd`): bump alpha, the
// matrix offset, the wrap, add-previous and the s24 overflow, leaving the stage's coordinate in
// tevcoord. `tc` is the stage's coordinate, already 0 when not below numtexgens.
std::string indirect_stage(unsigned n, std::uint32_t cmd, unsigned tc, unsigned ind_stages) {
    const std::string uv = "fixpoint_uv" + std::to_string(tc);
    if (cmd == 0) return "    tevcoord = (" + uv + " << 8) >> 8;\n";  // no wrap, no offset
    const unsigned bt = cmd & 3, fmt = cmd >> 2 & 3, bias = cmd >> 4 & 7, bs = cmd >> 7 & 3;
    const unsigned matrix_index = cmd >> 9 & 3, matrix_id = cmd >> 11 & 3, sw = cmd >> 13 & 7, tw = cmd >> 16 & 7;
    const bool add_prev = (cmd >> 20 & 1) != 0;
    // A stage naming an indirect stage that does not exist gets no offset and no bump alpha
    // (Dolphin's has_ind_stage); its wrap and add-previous still apply.
    const bool has_ind_stage = bt < ind_stages;
    const std::string ind = "iindtex" + std::to_string(bt), crd = "iindtevcrd" + std::to_string(n);
    std::string o;
    if (has_ind_stage && bs != 0) {
        // The alpha bits above the format's offset bits; alphabump keeps its value otherwise
        // (Dolphin's TODO: it is not reset).
        static constexpr const char* kBumpShift[4] = {"0", "5", "4", "3"};
        static constexpr char kField[3] = {'x', 'y', 'z'};
        o += "    alphabump = (" + ind + "." + kField[bs - 1] + " << " + kBumpShift[fmt] + ") & 248;\n";
    }
    // matrix_id 3 is invalid (make_pixel_key throws); Dolphin then applies no offset.
    if (has_ind_stage && matrix_index != 0 && matrix_id != 3) {
        static constexpr const char* kFmtShift[4] = {"0", "3", "4", "5"};
        static constexpr const char* kBiasField[8] = {"", "x", "y", "xy", "z", "xz", "yz", "xyz"};
        o += "    int3 " + crd + " = " + ind + " >> " + kFmtShift[fmt] + ";\n";
        if (bias != 0) o += "    " + crd + "." + kBiasField[bias] + " += " + (fmt == 0 ? "-128" : "1") + ";\n";
        const std::string m0 = "ind_matrix[" + std::to_string(2 * (matrix_index - 1)) + "]";
        const std::string m1 = "ind_matrix[" + std::to_string(2 * (matrix_index - 1) + 1) + "]";
        if (matrix_id == 0) {
            o += "    indtevtrans = int2(idot(" + m0 + ".xyz, " + crd + "), idot(" + m1 + ".xyz, " + crd + ")) >> 3;\n";
        } else {
            o += "    indtevtrans = int2(" + uv + " * " + crd + (matrix_id == 1 ? ".xx" : ".yy") + ") >> 8;\n";
        }
        o += "    if (" + m0 + ".w >= 0) indtevtrans >>= " + m0 + ".w; else indtevtrans <<= -" + m0 + ".w;\n";
    } else {
        o += "    indtevtrans = int2(0, 0);\n";
    }
    const auto wrap = [&](unsigned w, const char* c) -> std::string {
        if (w == 0) return uv + "." + c;
        if (w >= 6) return "0";  // ITW_0; 7 (invalid) behaves the same
        return uv + "." + c + " & " + std::to_string(((256 >> (w - 1)) << 7) - 1);
    };
    o += "    wrappedcoord = int2(" + wrap(sw, "x") + ", " + wrap(tw, "y") + ");\n";
    o += std::string("    tevcoord ") + (add_prev ? "+=" : "=") + " wrappedcoord + indtevtrans;\n";
    o += "    tevcoord = (tevcoord << 8) >> 8;\n";
    return o;
}

std::string alpha_compare(unsigned func, const char* ref) {
    static constexpr const char* kOps[8] = {"", " < ", " == ", " <= ", " > ", " != ", " >= ", ""};
    if (func == 0) return "false";
    if (func == 7) return "true";
    return std::string("(prev.a") + kOps[func] + ref + ")";
}

// What every pixel shader starts with: PixelConstants, the textures and the inputs and outputs.
void write_declarations(std::string& o, bool logic_op) {
    o += R"(cbuffer PixelConstants : register(b0) {
    int4 colors[4];
    int4 kcolors[4];
    int4 alpha_refs;
    int4 texdims[8];
    int4 fog_color;
    float4 fog_f;
    int4 fog_i;
    int4 ind_scale[2];
    int4 ind_matrix[6];
    float4 fog_range[3];
};
)";
    for (int i = 0; i < 8; ++i) {
        o += "Texture2D tex" + std::to_string(i) + " : register(t" + std::to_string(i) + ");\n";
        o += "SamplerState samp" + std::to_string(i) + " : register(s" + std::to_string(i) + ");\n";
    }
    o += R"(int4 sample_texture(Texture2D t, SamplerState s, int texmap, int2 uv) {
    float2 coords = float2(uv) / float2(texdims[texmap].xy * 128);
    return int4(round(255.0 * t.Sample(s, coords)));
}
int idot(int3 x, int3 y) {
    int3 t = x * y;
    return t.x + t.y + t.z;
}
struct PsIn {
    float4 pos : SV_Position;
    float4 col0 : COLOR0;
    float4 col1 : COLOR1;
)";
    for (int i = 0; i < 8; ++i) o += "    float3 tex" + std::to_string(i) + " : TEXCOORD" + std::to_string(i) + ";\n";
    o += "};\n";
    o += logic_op ? "struct PsOut { uint4 ocol0 : SV_Target0; };\n"
                      : "struct PsOut { float4 ocol0 : SV_Target0; float4 ocol1 : SV_Target1; };\n";
}

}  // namespace

std::string generate_pixel_shader(const PixelShaderKey& key) {
    std::string o;
    o.reserve(8192);
    o += "// GX pixel shader: " + std::to_string(key.stages) + " TEV stages, " + std::to_string(key.texgens) +
         " texgens\n";
    write_declarations(o, key.logic_op);
    if (key.alpha_test && key.early_z) o += "[earlydepthstencil]\n";
    o += R"(PsOut main(PsIn i) {
    PsOut o;
    int4 c0 = colors[1], c1 = colors[2], c2 = colors[3], prev = colors[0];
    int4 rastemp = int4(0, 0, 0, 0), textemp = int4(0, 0, 0, 0), konsttemp = int4(0, 0, 0, 0);
    int3 comp16 = int3(1, 256, 0), comp24 = int3(1, 256, 65536);
    int4 tevin_a, tevin_b, tevin_c, tevin_d;
    int2 tevcoord = int2(0, 0), wrappedcoord, tempcoord, indtevtrans;
    int alphabump = 0;
)";
    for (unsigned t = 0; t < key.texgens && t < 8; ++t) {
        const std::string n = std::to_string(t);
        o += "    int2 fixpoint_uv" + n + " = int2((i.tex" + n + ".z == 0.0 ? i.tex" + n + ".xy : i.tex" + n +
             ".xy / i.tex" + n + ".z) * float2(texdims[" + n + "].zw * 128));\n";
    }
    if (key.texgens == 0) o += "    int2 fixpoint_uv0 = int2(0, 0);\n";

    // The indirect lookups (GeneratePixelShaderCode): each indirect stage in use reads its map
    // at its coordinate scaled down by RAS1_SS0/1, as {alpha, blue, green}.
    for (unsigned i = 0; i < key.ind_stages && i < key.indirect.size(); ++i) {
        const IndirectStageKey& ind = key.indirect[i];
        if (!ind.used) continue;
        const std::string m = std::to_string(ind.texmap & 7);
        o += "    tempcoord = fixpoint_uv" + std::to_string(ind.texcoord < key.texgens ? ind.texcoord : 0) +
             " >> ind_scale[" + std::to_string(i / 2) + "]." + ((i & 1) != 0 ? "zw" : "xy") + ";\n";
        o += "    int3 iindtex" + std::to_string(i) + " = sample_texture(tex" + m + ", samp" + m + ", " + m +
             ", tempcoord).abg;\n";
    }

    for (unsigned n = 0; n < key.stages && n < key.stage.size(); ++n) {
        const TevStageKey& s = key.stage[n];
        const std::uint32_t cc = s.color, ac = s.alpha;
        const unsigned ca = cc >> 12 & 15, cb = cc >> 8 & 15, cc_c = cc >> 4 & 15, cd = cc & 15;
        const unsigned aa = ac >> 13 & 7, ab = ac >> 10 & 7, a_c = ac >> 7 & 7, ad = ac >> 4 & 7;
        o += "\n    // TEV stage " + std::to_string(n) + "\n";
        const auto color_uses = [&](unsigned arg) { return ca == arg || cb == arg || cc_c == arg || cd == arg; };
        const auto alpha_uses = [&](unsigned arg) { return aa == arg || ab == arg || a_c == arg || ad == arg; };
        o += indirect_stage(n, s.indirect, s.texcoord < key.texgens ? s.texcoord : 0, key.ind_stages);
        if (color_uses(10) || color_uses(11) || alpha_uses(5)) {
            const char* ras = s.ras == 0   ? "int4(round(i.col0 * 255.0))"
                              : s.ras == 1 ? "int4(round(i.col1 * 255.0))"
                              : s.ras == 5 ? "int4(alphabump, alphabump, alphabump, alphabump)"
                              : s.ras == 6 ? "(int4(1, 1, 1, 1) * (alphabump | (alphabump >> 5)))"
                                           : "int4(0, 0, 0, 0)";
            o += std::string("    rastemp = ") + ras + "." + swizzle(s.ras_swap) + ";\n";
        }
        if (s.texture && key.texgens != 0) {
            const std::string m = std::to_string(s.texmap & 7);
            o += "    textemp = sample_texture(tex" + m + ", samp" + m + ", " + m + ", tevcoord)." + swizzle(s.tex_swap) +
                 ";\n";
        } else if (key.texgens == 0) {
            o += "    textemp = int4(0, 0, 0, 0);\n";
        } else {
            o += "    textemp = int4(255, 255, 255, 255);\n";
        }
        if (color_uses(14) || alpha_uses(6)) {
            o += "    konsttemp = int4(" + konst_color(s.konst_color & 31) + ", " + konst_alpha(s.konst_alpha & 31) + ");\n";
        }
        o += std::string("    tevin_a = int4(") + kColorInputs[ca] + ", " + kAlphaInputs[aa] + ") & 255;\n";
        o += std::string("    tevin_b = int4(") + kColorInputs[cb] + ", " + kAlphaInputs[ab] + ") & 255;\n";
        o += std::string("    tevin_c = int4(") + kColorInputs[cc_c] + ", " + kAlphaInputs[a_c] + ") & 255;\n";
        o += std::string("    tevin_d = int4(") + kColorInputs[cd] + ", " + kAlphaInputs[ad] + ");\n";
        const bool c_clamp = (cc >> 19 & 1) != 0, a_clamp = (ac >> 19 & 1) != 0;
        o += std::string("    ") + kColorOutputs[cc >> 22 & 3] + " = clamp(" +
             ((cc >> 16 & 3) == 3 ? compare(false, cc) : regular("rgb", cc)) +
             (c_clamp ? ", int3(0, 0, 0), int3(255, 255, 255));\n" : ", int3(-1024, -1024, -1024), int3(1023, 1023, 1023));\n");
        o += std::string("    ") + kAlphaOutputs[ac >> 22 & 3] + " = clamp(" +
             ((ac >> 16 & 3) == 3 ? compare(true, ac) : regular("a", ac)) + (a_clamp ? ", 0, 255);\n" : ", -1024, 1023);\n");
    }
    {
        const TevStageKey& last = key.stage[(key.stages - 1u) & 15u];
        if ((last.color >> 22 & 3) != 0) o += std::string("    prev.rgb = ") + kColorOutputs[last.color >> 22 & 3] + ";\n";
        if ((last.alpha >> 22 & 3) != 0) o += std::string("    prev.a = ") + kAlphaOutputs[last.alpha >> 22 & 3] + ";\n";
    }
    o += "    prev = prev & 255;\n";

    if (key.alpha_test) {
        static constexpr const char* kLogic[4] = {" && ", " || ", " != ", " == "};
        o += "    if (!(" + alpha_compare(key.alpha_comp0 & 7u, "alpha_refs.x") + kLogic[key.alpha_logic & 3] +
             alpha_compare(key.alpha_comp1 & 7u, "alpha_refs.y") + ")) {\n        discard;\n    }\n";
    }
    // Dolphin's hardware finding: an alpha of 1 passes the alpha test but blends as 0.
    o += "    if (prev.a == 1) prev.a = 0;\n";
    if (key.dither && key.rgba6) {
        o += "    int2 dither = int2(i.pos.xy) & 1;\n";
        o += "    prev.rgb = (prev.rgb - (prev.rgb >> 6)) + (dither.x ^ dither.y) * 2 + dither.y;\n";
    }
    if (key.fog != 0) {
        o += "    int zCoord = clamp(int(round(i.pos.z * 16777215.0)), 0, 16777215);\n";
        if (key.fog_orthographic) {
            o += "    float ze = fog_f.x * float(zCoord) / 16777216.0;\n";
        } else {
            o += "    float ze = (fog_f.x * 16777216.0) / float(fog_i.y - (zCoord >> fog_i.w));\n";
        }
        if (key.fog_range) {
            o += "    float column = min(abs(i.pos.x * fog_f.w - fog_range[2].w) / 32.0, 9.999);\n";
            o += "    uint near_column = uint(column), far_column = near_column + 1;\n";
            o += "    ze *= lerp(fog_range[near_column >> 2][near_column & 3], fog_range[far_column >> 2][far_column & 3],\n";
            o += "               frac(column));\n";
        }
        o += "    float fog = clamp(ze - fog_f.y, 0.0, 1.0);\n";
        switch (key.fog) {
            case 4: o += "    fog = 1.0 - exp2(-8.0 * fog);\n"; break;
            case 5: o += "    fog = 1.0 - exp2(-8.0 * fog * fog);\n"; break;
            case 6: o += "    fog = exp2(-8.0 * (1.0 - fog));\n"; break;
            case 7: o += "    fog = 1.0 - fog;\n    fog = exp2(-8.0 * fog * fog);\n"; break;
            default: break;  // 2: linear
        }
        o += "    int ifog = int(round(fog * 256.0));\n";
        o += "    prev.rgb = (prev.rgb * (256 - ifog) + fog_color.rgb * ifog) >> 8;\n";
    }
    if (key.logic_op) {
        o += key.rgba6 ? "    o.ocol0 = uint4(prev & 0xFC);\n" : "    o.ocol0 = uint4(prev);\n";
    } else {
        o += key.rgba6 ? "    o.ocol0.rgb = float3(prev.rgb >> 2) / 63.0;\n" : "    o.ocol0.rgb = float3(prev.rgb) / 255.0;\n";
        o += key.dst_alpha ? "    o.ocol0.a = float(alpha_refs.w >> 2) / 63.0;\n" : "    o.ocol0.a = float(prev.a >> 2) / 63.0;\n";
        o += "    o.ocol1 = float4(0.0, 0.0, 0.0, float(prev.a) / 255.0);\n";
    }
    o += "    return o;\n}\n";
    return o;
}

GeneralConstants general_constants(const PixelShaderKey& key, const PixelConstants& constants) {
    GeneralConstants k;
    const unsigned texgens = key.texgens < 8 ? key.texgens : 8u, stages = key.stages < 16 ? key.stages : 16u;
    const auto coordinate = [&](unsigned c) { return static_cast<int>(c < texgens ? c : 0u); };
    const auto swap = [](const std::array<std::uint8_t, 4>& s) {
        return static_cast<int>((s[0] & 3u) | (s[1] & 3u) << 2 | (s[2] & 3u) << 4 | (s[3] & 3u) << 6);
    };
    const auto konst = [&](unsigned sel, std::size_t channel, bool alpha) {
        constexpr std::array<int, 8> kFractionValues{255, 223, 191, 159, 128, 96, 64, 32};
        if (sel < 8) return kFractionValues[sel];
        if (sel < 12 || (alpha && sel < 16)) return 0;
        if (sel < 16) return constants.konst[sel - 12][channel];
        return constants.konst[sel % 4][(sel - 16) / 4];
    };
    k.general = {stages, texgens, key.fog, texgens != 0 ? 1u : 0u};
    k.alpha = {key.alpha_comp0 & 7u, key.alpha_comp1 & 7u, key.alpha_logic & 3u, key.alpha_test ? 1u : 0u};
    k.flags[0] = (key.rgba6 ? 1u : 0u) | (key.dither ? 2u : 0u) | (key.dst_alpha ? 4u : 0u) |
                 (key.fog_orthographic ? 8u : 0u) | (key.fog_range ? 16u : 0u);
    for (unsigned n = 0; n < stages; ++n) {
        const TevStageKey& s = key.stage[n];
        auto& out = k.stage[n];
        const std::uint32_t cc = s.color, ac = s.alpha;
        for (unsigned arg = 0; arg < 4; ++arg) out.inputs[arg] = (cc >> (12 - 4 * arg) & 15) | (ac >> (13 - 3 * arg) & 7) << 16;
        const bool samples = s.texture && texgens != 0;
        out.what = {s.ras, samples ? s.texmap & 7u : 8u, static_cast<std::uint32_t>(coordinate(s.texcoord)),
                    (cc >> 22 & 3) | (ac >> 22 & 3) << 2};
        out.swaps[0] = swap(s.ras_swap) | swap(s.tex_swap) << 8;
        for (std::size_t c = 0; c < 4; ++c) {
            const std::uint32_t combiner = c < 3 ? cc : ac;
            const unsigned bias = combiner >> 16 & 3, scale = combiner >> 20 & 3;
            const bool subtract = (combiner >> 18 & 1) != 0, clamped = (combiner >> 19 & 1) != 0;
            out.konst[c] = c < 3 ? konst(s.konst_color & 31u, c, false) : konst(s.konst_alpha & 31u, 3, true);
            out.offset[c] = bias == 1 ? 128 : bias == 2 ? -128 : 0;
            out.left[c] = scale == 3 ? 0 : static_cast<int>(scale);
            out.round[c] = scale == 3 ? 0 : subtract ? 127 : 128;
            out.negate[c] = subtract ? -1 : 0;
            out.right[c] = scale == 3 ? 1 : 0;
            out.low[c] = clamped ? 0 : -1024;
            out.high[c] = clamped ? 255 : 1023;
            if (c < 2) continue;
            out.compare[c - 2] = bias == 3 ? 1 : 0;
            out.compare[c] = static_cast<int>(scale | (subtract ? 8u : 0u));
        }
        // indirect_stage()'s cases.
        const std::uint32_t cmd = s.indirect;
        const unsigned bt = cmd & 3, fmt = cmd >> 2 & 3, bias = cmd >> 4 & 7, bs = cmd >> 7 & 3;
        const unsigned index = cmd >> 9 & 3, id = cmd >> 11 & 3;
        const auto mask = [](unsigned w) { return w == 0 ? -1 : w >= 6 ? 0 : ((256 >> (w - 1)) << 7) - 1; };
        const bool offsets = bt < key.ind_stages && index != 0 && id != 3, bumps = bt < key.ind_stages && bs != 0;
        out.indirect = {8, 0, mask(cmd >> 13 & 7), mask(cmd >> 16 & 7)};
        // The coordinate matters if this stage reads its texture there or the next one adds to it.
        const bool adds = (cmd >> 20 & 1) != 0, added_to = n + 1 < stages && (key.stage[n + 1].indirect >> 20 & 1) != 0;
        out.bump = {3, 0, 0, (adds ? 1 : 0) | (samples || adds || added_to || offsets || bumps ? 2 : 0)};
        if (!offsets && !bumps) continue;
        out.indirect[0] = key.indirect[bt].texmap & 7;
        out.indirect[1] = coordinate(key.indirect[bt].texcoord);
        const auto& scales = constants.ind_scale[bt / 2];
        out.shift = {0, 0, scales[bt % 2 * 2], scales[bt % 2 * 2 + 1]};
        constexpr std::array<int, 4> kBump{0, 5, 4, 3}, kFormat{0, 3, 4, 5};
        if (bumps) out.bump[0] = static_cast<int>(bs - 1), out.bump[1] = kBump[fmt];
        if (!offsets) continue;
        out.bump[2] = kFormat[fmt];
        out.matrix[0] = id == 0 ? static_cast<int>(2 * index - 1) : id == 1 ? 8 : 9;
        for (unsigned f = 0; f < 3; ++f) out.matrix[1 + f] = (bias >> f & 1) == 0 ? 0 : fmt == 0 ? -128 : 1;
        out.shift[0] = constants.ind_matrix[2 * (index - 1)][3];
    }
    return k;
}

std::string generate_general_shader(GeneralVariant variant) {
    std::string o = "// GX pixel shader for any key\n";
    write_declarations(o, variant.logic_op);
    o += R"(struct Stage {
    uint4 inputs, what;
    int4 swaps, konst, offset, left, round, negate, right, low, high, compare, indirect, bump, matrix_, shift;
};
cbuffer GeneralConstants : register(b1) {
    uint4 general;
    uint4 alpha_test;
    uint4 flags;
    Stage stages[16];
};
int4 sample_map(uint m, int2 uv) {
    int4 t = int4(0, 0, 0, 0);
    [branch] switch (m) {
)";
    for (int i = 0; i < 8; ++i) {
        const std::string m = std::to_string(i);
        o += "        case " + m + ": t = sample_texture(tex" + m + ", samp" + m + ", " + m + ", uv); break;\n";
    }
    o += R"(    }
    return t;
}
int2 fixpoint(PsIn i, uint c) {
    float3 stq = float3(0, 0, 0);
    if (c >= general.y) return int2(0, 0);
    [branch] switch (c) {
)";
    for (int i = 0; i < 8; ++i) o += "        case " + std::to_string(i) + ": stq = i.tex" + std::to_string(i) + "; break;\n";
    o += R"(    }
    return int2((stq.z == 0.0 ? stq.xy : stq.xy / stq.z) * float2(texdims[c].zw * 128));
}
int channel(int4 v, uint c) { return (c & 2) != 0 ? ((c & 1) != 0 ? v.a : v.b) : ((c & 1) != 0 ? v.g : v.r); }
int4 swapped(int4 v, uint s) { return int4(channel(v, s), channel(v, s >> 2), channel(v, s >> 4), channel(v, s >> 6)); }
struct Registers { int4 prev, c0, c1, c2, tex, ras, konst; };
int4 combiner_input(uint arg, Registers r) {
    uint c = arg & 15, a = arg >> 16;
    int4 low = (c & 4) != 0 ? ((c & 2) != 0 ? r.c2 : r.c1) : ((c & 2) != 0 ? r.c0 : r.prev);
    int4 high = (c & 4) != 0 ? ((c & 1) != 0 ? ((c & 2) != 0 ? int4(0, 0, 0, 0) : int4(128, 128, 128, 128))
                                             : ((c & 2) != 0 ? r.konst : int4(255, 255, 255, 255)))
                             : ((c & 2) != 0 ? r.ras : r.tex);
    int4 v = (c & 8) != 0 ? high : low;
    int3 color = (c & 1) != 0 && c < 12 ? v.aaa : v.rgb;
    int alpha = (a & 4) != 0 ? ((a & 2) != 0 ? ((a & 1) != 0 ? 0 : r.konst.a) : ((a & 1) != 0 ? r.ras.a : r.tex.a))
                             : ((a & 2) != 0 ? ((a & 1) != 0 ? r.c2.a : r.c1.a) : ((a & 1) != 0 ? r.c0.a : r.prev.a));
    return int4(color, alpha);
}
// A compare stage's four results; `mode` as its GX scale, 8 for ==.
int4 compared(int4 a, int4 b, int4 c, int4 d, uint mode) {
    bool eq = (mode & 8) != 0;
    if ((mode & 3) == 3) return d + ((eq ? a == b : a > b) ? c : int4(0, 0, 0, 0));
    int3 weights = int3(1, (mode & 3) != 0 ? 256 : 0, (mode & 3) == 2 ? 65536 : 0);
    int left = idot(a.rgb, weights), right = idot(b.rgb, weights);
    return d + ((eq ? left == right : left > right) ? c : int4(0, 0, 0, 0));
}
bool passes(int alpha, uint func, int ref) {
    return ((func & 1) != 0 && alpha < ref) || ((func & 2) != 0 && alpha == ref) || ((func & 4) != 0 && alpha > ref);
}
)";
    if (variant.early_z) o += "[earlydepthstencil]\n";
    o += R"(PsOut main(PsIn i) {
    PsOut o;
    Registers r;
    r.prev = colors[0], r.c0 = colors[1], r.c1 = colors[2], r.c2 = colors[3];
    r.tex = r.ras = r.konst = int4(0, 0, 0, 0);
    int4 ras0 = int4(round(i.col0 * 255.0)), ras1 = int4(round(i.col1 * 255.0)), result = int4(0, 0, 0, 0);
    int2 tevcoord = int2(0, 0);
    int alphabump = 0;
    [loop] for (uint n = 0; n < general.x; ++n) {
        Stage s = stages[n];
        [branch] if ((s.bump.w & 2) != 0) {
            int2 uv = fixpoint(i, s.what.z), offset = int2(0, 0);
            [branch] if (s.indirect.x < 8) {
                int3 texel = sample_map(s.indirect.x, fixpoint(i, s.indirect.y) >> s.shift.zw).abg;
                if (s.bump.x < 3) alphabump = (channel(int4(texel, 0), s.bump.x) << s.bump.y) & 248;
                int3 crd = (texel >> s.bump.z) + s.matrix_.yzw;
                [branch] if (s.matrix_.x >= 8) {
                    offset = (uv * (s.matrix_.x == 8 ? crd.x : crd.y)) >> 8;
                } else if (s.matrix_.x != 0) {
                    offset = int2(idot(ind_matrix[s.matrix_.x - 1].xyz, crd), idot(ind_matrix[s.matrix_.x].xyz, crd)) >> 3;
                }
                offset = s.shift.x >= 0 ? offset >> s.shift.x : offset << -s.shift.x;
            }
            int2 moved = (uv & s.indirect.zw) + offset;
            tevcoord = (((s.bump.w & 1) != 0 ? tevcoord + moved : moved) << 8) >> 8;
        }
        int4 raster = s.what.x == 0 ? ras0 : s.what.x == 1 ? ras1 : s.what.x == 5 ? alphabump.xxxx
                    : s.what.x == 6 ? (alphabump | (alphabump >> 5)).xxxx : int4(0, 0, 0, 0);
        r.ras = swapped(raster, s.swaps.x);
        r.konst = s.konst;
        r.tex = general.w != 0 ? int4(255, 255, 255, 255) : int4(0, 0, 0, 0);
        [branch] if (s.what.y < 8) r.tex = swapped(sample_map(s.what.y, tevcoord), s.swaps.x >> 8);

        int4 a = combiner_input(s.inputs.x, r) & 255, b = combiner_input(s.inputs.y, r) & 255;
        int4 c = combiner_input(s.inputs.z, r) & 255, d = combiner_input(s.inputs.w, r);
        int4 lerped = ((((a << 8) + (b - a) * (c + (c >> 7))) << s.left) + s.round) >> 8;
        result = (((d + s.offset) << s.left) + ((lerped ^ s.negate) - s.negate)) >> s.right;
        [branch] if ((s.compare.x | s.compare.y) != 0) {
            if (s.compare.x != 0) result.rgb = compared(a, b, c, d, s.compare.z).rgb;
            if (s.compare.y != 0) result.a = compared(a, b, c, d, s.compare.w).a;
        }
        result = clamp(result, s.low, s.high);
        uint color_to = s.what.w & 3, alpha_to = s.what.w >> 2;
        r.prev = int4(color_to == 0 ? result.rgb : r.prev.rgb, alpha_to == 0 ? result.a : r.prev.a);
        r.c0 = int4(color_to == 1 ? result.rgb : r.c0.rgb, alpha_to == 1 ? result.a : r.c0.a);
        r.c1 = int4(color_to == 2 ? result.rgb : r.c1.rgb, alpha_to == 2 ? result.a : r.c1.a);
        r.c2 = int4(color_to == 3 ? result.rgb : r.c2.rgb, alpha_to == 3 ? result.a : r.c2.a);
    }
    int4 prev = result & 255;  // the last stage's, wherever it went

    if (alpha_test.w != 0) {
        bool first = passes(prev.a, alpha_test.x, alpha_refs.x), second = passes(prev.a, alpha_test.y, alpha_refs.y);
        uint logic = alpha_test.z;
        if (!(logic == 0 ? first && second : logic == 1 ? first || second : logic == 2 ? first != second : first == second))
            discard;
    }
    if (prev.a == 1) prev.a = 0;
    bool rgba6 = (flags.x & 1) != 0;
    if ((flags.x & 3) == 3) {
        int2 dither = int2(i.pos.xy) & 1;
        prev.rgb = (prev.rgb - (prev.rgb >> 6)) + (dither.x ^ dither.y) * 2 + dither.y;
    }
    if (general.z != 0) {
        int zCoord = clamp(int(round(i.pos.z * 16777215.0)), 0, 16777215);
        float ze = (flags.x & 8) != 0 ? fog_f.x * float(zCoord) / 16777216.0
                                      : (fog_f.x * 16777216.0) / float(fog_i.y - (zCoord >> fog_i.w));
        if ((flags.x & 16) != 0) {
            float column = min(abs(i.pos.x * fog_f.w - fog_range[2].w) / 32.0, 9.999);
            uint near_column = uint(column), far_column = near_column + 1;
            ze *= lerp(fog_range[near_column >> 2][near_column & 3], fog_range[far_column >> 2][far_column & 3],
                       frac(column));
        }
        float fog = clamp(ze - fog_f.y, 0.0, 1.0);
        if (general.z == 4) fog = 1.0 - exp2(-8.0 * fog);
        else if (general.z == 5) fog = 1.0 - exp2(-8.0 * fog * fog);
        else if (general.z == 6) fog = exp2(-8.0 * (1.0 - fog));
        else if (general.z == 7) fog = exp2(-8.0 * (1.0 - fog) * (1.0 - fog));
        int ifog = int(round(fog * 256.0));
        prev.rgb = (prev.rgb * (256 - ifog) + fog_color.rgb * ifog) >> 8;
    }
)";
    if (variant.logic_op) {
        o += "    o.ocol0 = uint4(rgba6 ? prev & 0xFC : prev);\n";
    } else {
        o += R"(    o.ocol0.rgb = rgba6 ? float3(prev.rgb >> 2) / 63.0 : float3(prev.rgb) / 255.0;
    o.ocol0.a = float((flags.x & 4) != 0 ? alpha_refs.w >> 2 : prev.a >> 2) / 63.0;
    o.ocol1 = float4(0.0, 0.0, 0.0, float(prev.a) / 255.0);
)";
    }
    o += "    return o;\n}\n";
    return o;
}

std::vector<std::uint8_t> compile_pixel_shader(std::string_view hlsl) {
    Microsoft::WRL::ComPtr<ID3DBlob> code, errors;
    const HRESULT hr = D3DCompile(hlsl.data(), hlsl.size(), "gx_pixel", nullptr, nullptr, "main", "ps_5_0",
                                  D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr)) {
        char text[16];
        std::snprintf(text, sizeof text, "0x%08X", static_cast<unsigned>(hr));
        std::string message = std::string("Direct3D 11: D3DCompile (GX pixel shader) failed with HRESULT ") + text;
        if (errors) message += ": " + std::string(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize());
        throw BackendError(message);
    }
    const auto* bytes = static_cast<const std::uint8_t*>(code->GetBufferPointer());
    return {bytes, bytes + code->GetBufferSize()};
}

}  // namespace ezy::gc::gx::d3d11
