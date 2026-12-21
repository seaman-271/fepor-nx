// SPDX-License-Identifier: GPL-2.0-or-later
// TEV combiner -> GLSL 460 for deko3d's uam compiler. A port of
// reference/fepor-recomp/crates/gx/src/tev.rs: the same formulas, swaps,
// KONST selectors and alpha test, with the stage structure baked into the
// source and the registers in a std140 uniform block (layout as tev.rs).
#include "fepor/tev_glsl.h"

#include <algorithm>
#include <cstdio>

namespace fepor::rt {
namespace {

constexpr const char* kKonstFractions[8] = {"1.0", "0.875", "0.75", "0.625", "0.5", "0.375", "0.25", "0.125"};
constexpr const char* kRegs[4] = {"prev", "r0", "r1", "r2"};
constexpr const char* kBias[3] = {"0.0", "0.5", "-0.5"};  // bias 3 is compare mode
constexpr const char* kScale[4] = {"1.0", "2.0", "4.0", "0.5"};
constexpr const char* kChannel = "rgba";

std::string hex16(uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof buf, "%016llx", (unsigned long long)v);
    return buf;
}

// vec3 expression for a KONST colour selection (tev.rs::konst_rgb).
std::string konst_rgb(uint8_t sel) {
    if (sel <= 7) return std::string("vec3(") + kKonstFractions[sel] + ")";
    if (sel >= 12 && sel <= 15) return "u.konst[" + std::to_string(sel - 12) + "].rgb";
    if (sel >= 16 && sel <= 31) {
        const int k = sel - 16;
        return std::string("vec3(u.konst[") + std::to_string(k & 3) + "]." + kChannel[(k >> 2) & 3] + ")";
    }
    return "vec3(1.0)";
}

// float expression for a KONST alpha selection (tev.rs::konst_a).
std::string konst_a(uint8_t sel) {
    if (sel <= 7) return kKonstFractions[sel];
    if (sel >= 16 && sel <= 31) {
        const int k = sel - 16;
        return std::string("u.konst[") + std::to_string(k & 3) + "]." + kChannel[(k >> 2) & 3];
    }
    return "1.0";
}

std::string swizzle(const std::string& var, const uint8_t table[4]) {
    std::string s = "vec4(";
    for (int k = 0; k < 4; k++) {
        if (k) s += ", ";
        s += var;
        s += '.';
        s += "xyzw"[table[k] & 3];
    }
    return s + ")";
}

// vec3 expression for the colour argument `code` (tev.rs::color_arg).
std::string color_arg(uint32_t code, const GxTevStage& st) {
    switch (code) {
        case 0: return "prev.rgb";
        case 1: return "vec3(prev.a)";
        case 2: return "r0.rgb";
        case 3: return "vec3(r0.a)";
        case 4: return "r1.rgb";
        case 5: return "vec3(r1.a)";
        case 6: return "r2.rgb";
        case 7: return "vec3(r2.a)";
        case 8: return "tex.rgb";
        case 9: return "vec3(tex.a)";
        case 10: return "ras.rgb";
        case 11: return "vec3(ras.a)";
        case 12: return "vec3(1.0)";
        case 13: return "vec3(0.5)";
        case 14: return konst_rgb(st.konst_color);
        default: return "vec3(0.0)";
    }
}

// float expression for the alpha argument `code` (tev.rs::alpha_arg).
std::string alpha_arg(uint32_t code, const GxTevStage& st) {
    switch (code) {
        case 0: return "prev.a";
        case 1: return "r0.a";
        case 2: return "r1.a";
        case 3: return "r2.a";
        case 4: return "tex.a";
        case 5: return "ras.a";
        case 6: return konst_a(st.konst_alpha);
        default: return "0.0";
    }
}

std::string compare(bool gt, const std::string& a, const std::string& b) {
    return a + (gt ? " > " : " == ") + b;
}

// Alpha test comparison against the reference expression `ref` (tev.rs::cmp_fn).
std::string alpha_cmp(uint32_t mode, const char* ref) {
    const std::string r(ref);
    switch (mode) {
        case 0: return "false";
        case 1: return "aq < " + r;
        case 2: return "aq == " + r;
        case 3: return "aq <= " + r;
        case 4: return "aq > " + r;
        case 5: return "aq != " + r;
        case 6: return "aq >= " + r;
        default: return "true";
    }
}

}  // namespace

uint64_t tev_shader_key(const GxRenderState& s) {
    uint64_t h = 0xcbf29ce484222325ull;
    auto mix = [&h](uint64_t v) { h = (h ^ v) * 0x100000001b3ull; };
    const uint32_t stages = std::min<uint32_t>(s.num_tev_stages, 16);
    mix(s.alpha_compare);
    mix(stages);
    for (uint32_t i = 0; i < stages; i++) {
        const GxTevStage& st = s.tev[i];
        mix(st.color_env);
        mix(st.alpha_env);
        mix((uint64_t)st.texmap | (uint64_t)st.texcoord << 8 | (uint64_t)(st.tex_enable != 0) << 16 |
            (uint64_t)st.chan << 24);
        mix((uint64_t)st.konst_color | (uint64_t)st.konst_alpha << 8);
    }
    for (int t = 0; t < 4; t++) {
        mix((uint64_t)s.swaps[t][0] | (uint64_t)s.swaps[t][1] << 8 | (uint64_t)s.swaps[t][2] << 16 |
            (uint64_t)s.swaps[t][3] << 24);
    }
    return h;
}

void tev_uniforms(const GxRenderState& s, float out[kTevUniformFloats]) {
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 4; k++) out[i * 4 + k] = (float)s.tev_regs[i][k] / 255.0f;
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 4; k++) out[16 + i * 4 + k] = (float)s.konst[i][k] / 255.0f;
    out[32] = (float)(s.alpha_compare & 0xFF);
    out[33] = (float)((s.alpha_compare >> 8) & 0xFF);
    out[34] = 0.0f;
    out[35] = 0.0f;
}

int tev_tex_inputs(const GxRenderState& s) {
    int n = 0;
    const uint32_t stages = std::min<uint32_t>(s.num_tev_stages, 16);
    for (uint32_t i = 0; i < stages; i++)
        if (s.tev[i].tex_enable) n = std::max(n, (int)(s.tev[i].texcoord & 7) + 1);
    return n;
}

std::string tev_glsl_vert(int n_uv) {
    n_uv = std::clamp(n_uv, 0, 8);
    std::string o;
    o.reserve(512);
    o += "#version 460\n";
    o += "// TEV passthrough vertex shader (clip-space position, colours, texture coordinates).\n";
    o += "layout(location = 0) in vec4 a_pos;\n";
    o += "layout(location = 1) in vec4 a_c0;\n";
    o += "layout(location = 2) in vec4 a_c1;\n";
    for (int k = 0; k < n_uv; k++)
        o += "layout(location = " + std::to_string(3 + k) + ") in vec3 a_u" + std::to_string(k) + ";\n";
    o += "layout(location = 0) out vec4 v_c0;\n";
    o += "layout(location = 1) out vec4 v_c1;\n";
    for (int k = 0; k < n_uv; k++)
        o += "layout(location = " + std::to_string(2 + k) + ") out vec3 v_u" + std::to_string(k) + ";\n";
    o += "void main() {\n";
    o += "  gl_Position = a_pos;\n";
    o += "  v_c0 = a_c0;\n";
    o += "  v_c1 = a_c1;\n";
    for (int k = 0; k < n_uv; k++) o += "  v_u" + std::to_string(k) + " = a_u" + std::to_string(k) + ";\n";
    o += "}\n";
    return o;
}

std::string tev_glsl_frag(const GxRenderState& s) {
    const uint32_t stages = std::min<uint32_t>(s.num_tev_stages, 16);
    std::string o;
    o.reserve(4096);
    o += "#version 460\n";
    o += "// TEV combiner, generated by tev_glsl.cpp (key " + hex16(tev_shader_key(s)) + ").\n";
    o += "layout(binding = 0, std140) uniform Tev {\n";
    o += "  vec4 regs[4];\n";
    o += "  vec4 konst[4];\n";
    o += "  vec4 atest;\n";
    o += "} u;\n";
    bool used_tex[8] = {};
    for (uint32_t n = 0; n < stages; n++)
        if (s.tev[n].tex_enable) used_tex[s.tev[n].texmap & 7] = true;
    for (int m = 0; m < 8; m++)
        if (used_tex[m])
            o += "layout(binding = " + std::to_string(m) + ") uniform sampler2D t" + std::to_string(m) + ";\n";
    o += "layout(location = 0) in vec4 v_c0;\n";
    o += "layout(location = 1) in vec4 v_c1;\n";
    const int n_uv = tev_tex_inputs(s);
    for (int k = 0; k < n_uv; k++)
        o += "layout(location = " + std::to_string(2 + k) + ") in vec3 v_u" + std::to_string(k) + ";\n";
    o += "layout(location = 0) out vec4 o_color;\n";
    o += "void main() {\n";
    o += "  vec4 prev = u.regs[0];\n";
    o += "  vec4 r0 = u.regs[1];\n";
    o += "  vec4 r1 = u.regs[2];\n";
    o += "  vec4 r2 = u.regs[3];\n";
    o += "  vec4 tex = vec4(1.0);\n";
    o += "  vec4 ras = vec4(1.0);\n";

    for (uint32_t n = 0; n < stages; n++) {
        const GxTevStage& st = s.tev[n];
        const uint32_t ce = st.color_env, ae = st.alpha_env;
        o += "  // stage " + std::to_string(n) + "\n  {\n";
        if (st.tex_enable) {
            const int m = st.texmap & 7, c = st.texcoord & 7;
            const std::string uv = "v_u" + std::to_string(c);
            o += "    vec4 ts = texture(t" + std::to_string(m) + ", " + uv + ".xy / " + uv + ".z);\n";
            o += "    tex = " + swizzle("ts", s.swaps[(ae >> 2) & 3]) + ";\n";
        } else {
            o += "    tex = vec4(1.0);\n";
        }
        if (st.chan == 0) {
            o += "    ras = " + swizzle("v_c0", s.swaps[ae & 3]) + ";\n";
        } else if (st.chan == 1) {
            o += "    ras = " + swizzle("v_c1", s.swaps[ae & 3]) + ";\n";
        } else {
            o += "    ras = vec4(0.0);\n";
        }

        // colour combiner
        const uint32_t d = ce & 15, c = (ce >> 4) & 15, b = (ce >> 8) & 15, a = (ce >> 12) & 15;
        const uint32_t cbias = (ce >> 16) & 3, cop = (ce >> 18) & 1, cclamp = (ce >> 19) & 1;
        const uint32_t cscale = (ce >> 20) & 3, cdest = (ce >> 22) & 3;
        o += "    vec3 ia = " + color_arg(a, st) + ";\n";
        o += "    vec3 ib = " + color_arg(b, st) + ";\n";
        o += "    vec3 ic = " + color_arg(c, st) + ";\n";
        o += "    vec3 id = " + color_arg(d, st) + ";\n";
        o += "    vec3 cres;\n";
        if (cbias == 3) {
            const bool gt = cop == 0;
            if (cscale == 3) {
                auto sel = [&](char ch) {
                    const std::string x = std::string("floor(ia.") + ch + " * 255.0 + 0.5)";
                    const std::string y = std::string("floor(ib.") + ch + " * 255.0 + 0.5)";
                    return std::string("(") + compare(gt, x, y) + ") ? ic." + ch + " : 0.0";
                };
                o += "    cres = id + vec3(" + sel('r') + ", " + sel('g') + ", " + sel('b') + ");\n";
            } else {
                auto value = [&](const char* x) {
                    const std::string r = std::string("floor(") + x + ".r * 255.0 + 0.5)";
                    if (cscale == 0) return r;
                    const std::string g = std::string("floor(") + x + ".g * 255.0 + 0.5)";
                    if (cscale == 1) return "(" + g + " * 256.0 + " + r + ")";
                    const std::string bl = std::string("floor(") + x + ".b * 255.0 + 0.5)";
                    return "(" + bl + " * 65536.0 + " + g + " * 256.0 + " + r + ")";
                };
                o += "    bool csel = " + compare(gt, value("ia"), value("ib")) + ";\n";
                o += "    cres = id + (csel ? ic : vec3(0.0));\n";
            }
        } else {
            const char* sign = cop == 1 ? "-" : "";
            o += std::string("    cres = (id + ") + sign + "mix(ia, ib, ic) + vec3(" + kBias[cbias] + ")) * " +
                 kScale[cscale] + ";\n";
        }
        if (cclamp == 1) {
            o += "    cres = clamp(cres, vec3(0.0), vec3(1.0));\n";
        } else {
            o += "    cres = clamp(cres, vec3(-1024.0 / 255.0), vec3(1023.0 / 255.0));\n";
        }

        // alpha combiner
        const uint32_t ad = (ae >> 4) & 7, ac = (ae >> 7) & 7, ab = (ae >> 10) & 7, aa = (ae >> 13) & 7;
        const uint32_t abias = (ae >> 16) & 3, aop = (ae >> 18) & 1, aclamp = (ae >> 19) & 1;
        const uint32_t ascale = (ae >> 20) & 3, adest = (ae >> 22) & 3;
        o += "    float xa = " + alpha_arg(aa, st) + ";\n";
        o += "    float xb = " + alpha_arg(ab, st) + ";\n";
        o += "    float xc = " + alpha_arg(ac, st) + ";\n";
        o += "    float xd = " + alpha_arg(ad, st) + ";\n";
        o += "    float ares;\n";
        if (abias == 3) {
            const bool gt = aop == 0;
            const std::string sel = compare(gt, "floor(xa * 255.0 + 0.5)", "floor(xb * 255.0 + 0.5)");
            o += "    ares = xd + ((" + sel + ") ? xc : 0.0);\n";
        } else {
            const char* sign = aop == 1 ? "-" : "";
            o += std::string("    ares = (xd + ") + sign + "mix(xa, xb, xc) + " + kBias[abias] + ") * " +
                 kScale[ascale] + ";\n";
        }
        if (aclamp == 1) {
            o += "    ares = clamp(ares, 0.0, 1.0);\n";
        } else {
            o += "    ares = clamp(ares, -1024.0 / 255.0, 1023.0 / 255.0);\n";
        }
        o += std::string("    ") + kRegs[cdest & 3] + ".rgb = cres;\n";
        o += std::string("    ") + kRegs[adest & 3] + ".a = ares;\n";
        o += "  }\n";
    }

    // alpha test: comp0/ref0 and comp1/ref1 combined with and/or/xor/xnor
    const uint32_t c0 = (s.alpha_compare >> 16) & 7, c1 = (s.alpha_compare >> 19) & 7;
    const uint32_t logic = (s.alpha_compare >> 22) & 3;
    if (!(c0 == 7 && c1 == 7 && logic == 0)) {
        o += "  {\n";
        o += "    float aq = floor(prev.a * 255.0 + 0.5);\n";
        o += "    bool t0 = " + alpha_cmp(c0, "u.atest.x") + ";\n";
        o += "    bool t1 = " + alpha_cmp(c1, "u.atest.y") + ";\n";
        const char* pass = logic == 0 ? "(t0 && t1)"
                            : logic == 1 ? "(t0 || t1)"
                            : logic == 2 ? "(t0 != t1)"
                                         : "(t0 == t1)";
        o += std::string("    if (!") + pass + ") discard;\n";
        o += "  }\n";
    }
    o += "  o_color = clamp(prev, vec4(0.0), vec4(1.0));\n";
    o += "}\n";
    return o;
}

}  // namespace fepor::rt
