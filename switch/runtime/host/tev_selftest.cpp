// SPDX-License-Identifier: GPL-2.0-or-later
// Synthetic TEV states for tools/tev-check.sh: writes the GLSL of every
// combiner branch (compare modes of every scale, KONST selectors 0..31, swap
// tables, texture sets, alpha test modes and logic, 16-stage chains) whether
// or not a scripted game run reaches that branch.
//
// Usage: fepor-tev-selftest DIR
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "fepor/rt.h"
#include "fepor/tev_glsl.h"

using namespace fepor::rt;

namespace {

int g_count = 0;
int g_fail = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "tev-selftest: FAIL %s\n", what);
        g_fail += 1;
    }
}

void write(const std::string& dir, const std::string& name, const std::string& src) {
    const std::string path = dir + "/" + name;
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        std::fprintf(stderr, "tev-selftest: cannot write %s\n", path.c_str());
        std::exit(1);
    }
    std::fwrite(src.data(), 1, src.size(), f);
    std::fclose(f);
    g_count += 1;
}

uint32_t color_env(uint32_t d, uint32_t a, uint32_t b, uint32_t c, uint32_t bias, uint32_t op, uint32_t clamp,
                   uint32_t scale, uint32_t dest) {
    return d | a << 4 | b << 8 | c << 12 | bias << 16 | op << 18 | clamp << 19 | scale << 20 | dest << 22;
}

uint32_t alpha_env(uint32_t d, uint32_t a, uint32_t b, uint32_t c, uint32_t bias, uint32_t op, uint32_t clamp,
                   uint32_t scale, uint32_t dest) {
    return d << 4 | a << 13 | b << 10 | c << 7 | bias << 16 | op << 18 | clamp << 19 | scale << 20 | dest << 22;
}

void default_swaps(GxRenderState& s) {
    for (int t = 0; t < 4; t++)
        for (int k = 0; k < 4; k++) s.swaps[t][k] = (uint8_t)k;
}

// One stage that copies COLOR0 through: colour d = ras.rgb (10), alpha d = ras.a (5).
GxTevStage passthrough_stage(uint32_t chan) {
    GxTevStage st;
    st.color_env = color_env(10, 15, 15, 15, 0, 0, 1, 0, 0);
    st.alpha_env = alpha_env(5, 7, 7, 7, 0, 0, 1, 0, 0);
    st.chan = (uint8_t)chan;
    return st;
}

void emit(const std::string& dir, const std::string& name, const GxRenderState& s) {
    write(dir, "frag_syn_" + name + ".glsl", tev_glsl_frag(s));
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: %s DIR\n", argv[0]);
        return 2;
    }
    const std::string dir = argv[1];

    // The other half of the contract: uniform layout, shader key and vertex
    // stride (mirrors the tev.rs unit tests and adds the uniform independence).
    {
        GxRenderState s;
        default_swaps(s);
        s.num_tev_stages = 1;
        s.tev_regs[1][0] = 255;
        s.tev_regs[1][1] = 0;
        s.tev_regs[1][2] = -255;
        s.tev_regs[1][3] = 51;
        s.konst[2][0] = 255;
        s.konst[2][1] = 128;
        s.konst[2][2] = 0;
        s.konst[2][3] = 255;
        s.alpha_compare = 0x80u | 0x10u << 8;
        float u[kTevUniformFloats];
        tev_uniforms(s, u);
        check(u[4] == 1.0f && u[5] == 0.0f && u[6] == -1.0f && std::fabs(u[7] - 0.2f) < 1e-6f,
              "uniform regs 1 = 255, 0, -255, 51 -> 1.0, 0.0, -1.0, 0.2");
        check(u[16 + 8] == 1.0f && std::fabs(u[16 + 9] - 128.0f / 255.0f) < 1e-6f && u[16 + 10] == 0.0f &&
                  u[16 + 11] == 1.0f,
              "uniform konst 2 = 255, 128, 0, 255");
        check(u[32] == 128.0f && u[33] == 16.0f && u[34] == 0.0f && u[35] == 0.0f,
              "uniform alpha test references at 32/33, padding 0");

        // The key covers what is baked into the source and ignores the uniforms.
        const uint64_t k0 = tev_shader_key(s);
        GxRenderState t = s;
        t.tev_regs[1][0] = 0;
        t.konst[0][1] = 7;
        check(tev_shader_key(t) == k0, "shader key ignores the register and KONST values (they are uniforms)");
        t = s;
        t.alpha_compare ^= 1u;  // ref0 bit: tev.rs hashes alpha_compare whole
        check(tev_shader_key(t) != k0, "shader key follows the alpha test register");
        t = s;
        t.alpha_compare |= 1u << 16;  // alpha compare mode 0 -> 1
        check(tev_shader_key(t) != k0, "shader key follows the alpha test compare mode");
        t = s;
        t.tev[0].color_env ^= 1u;
        check(tev_shader_key(t) != k0, "shader key follows a stage colour operation");
        t = s;
        t.swaps[2][1] ^= 1u;
        check(tev_shader_key(t) != k0, "shader key follows a swap table");
        t = s;
        t.num_tev_stages = 2;
        check(tev_shader_key(t) != k0, "shader key follows the stage count");

        t = s;
        t.num_tev_stages = 1;
        check(tev_tex_inputs(t) == 0, "tex inputs 0 without textured stages");
        t.tev[0].tex_enable = 1;
        t.tev[0].texcoord = 5;
        check(tev_tex_inputs(t) == 6, "tex inputs = highest textured texcoord + 1");
        check(tev_vertex_stride(0) == 24 && tev_vertex_stride(1) == 36 && tev_vertex_stride(8) == 120,
              "vertex stride 24 + 12 * n_uv");
    }

    // Colour and alpha argument codes with all bias, op, clamp, scale and
    // destination values cycled across 16 stages.
    {
        GxRenderState s;
        default_swaps(s);
        s.num_tev_stages = 16;
        for (int n = 0; n < 16; n++) {
            GxTevStage& st = s.tev[n];
            st.color_env = color_env((uint32_t)(n & 15), (uint32_t)((n + 3) & 15), (uint32_t)((n + 7) & 15),
                                     (uint32_t)((n + 11) & 15), (uint32_t)(n & 3), (uint32_t)((n >> 2) & 1),
                                     (uint32_t)((n >> 3) & 1), (uint32_t)((n >> 1) & 3), (uint32_t)(n & 3));
            st.alpha_env = alpha_env((uint32_t)(n % 7), (uint32_t)((n + 1) % 7), (uint32_t)((n + 3) % 7),
                                     (uint32_t)((n + 5) % 7), (uint32_t)(n & 3), (uint32_t)((n >> 2) & 1),
                                     (uint32_t)((n >> 3) & 1), (uint32_t)((n >> 1) & 3), (uint32_t)(n & 3));
            st.chan = (uint8_t)(n % 3);
            st.tex_enable = (uint8_t)(n == 0 || n == 5);
            st.texmap = (uint8_t)(n & 7);
            st.texcoord = (uint8_t)(n % 8);
        }
        emit(dir, "args16", s);
    }

    // Colour compare: bias 3, op greater (0) and equal (1), every scale
    // (0 = R, 1 = RG, 2 = RGB packed 16 bit and 3 = per-channel), both clamps.
    for (int op = 0; op < 2; op++) {
        for (int scale = 0; scale < 4; scale++) {
            GxRenderState s;
            default_swaps(s);
            s.num_tev_stages = 4;
            for (int n = 0; n < 4; n++) {
                GxTevStage& st = s.tev[n];
                // a = prev.rgb, b = ras.rgb, c = 1.0, d = KONST0 or texture; chan alternates
                st.color_env = color_env(12 + (uint32_t)(n & 1), 0, 10, (uint32_t)(12 + n % 2), 3, (uint32_t)op,
                                         (uint32_t)(n & 1), (uint32_t)scale, 0);
                st.alpha_env = alpha_env(0, 0, 1, 4, 0, 0, 1, 0, (uint32_t)(n & 3));
                st.chan = (uint8_t)(n & 1);
                st.tex_enable = (uint8_t)(n == 1);
                st.texmap = (uint8_t)n;
                st.texcoord = (uint8_t)n;
                st.konst_color = (uint8_t)(16 + n);
            }
            s.alpha_compare = 7 << 16 | 7 << 19;
            emit(dir, "ccmp_o" + std::to_string(op) + "_s" + std::to_string(scale), s);
        }
    }

    // Alpha compare: bias 3, op greater/equal, every scale, every alpha arg.
    for (int op = 0; op < 2; op++) {
        for (int scale = 0; scale < 4; scale++) {
            GxRenderState s;
            default_swaps(s);
            s.num_tev_stages = 4;
            for (int n = 0; n < 4; n++) {
                GxTevStage& st = s.tev[n];
                st.color_env = color_env(10, 15, 15, 15, 0, 0, 1, 0, 0);
                st.alpha_env =
                    alpha_env((uint32_t)(n % 7), (uint32_t)((n + 1) % 5), (uint32_t)((n + 2) % 5),
                              (uint32_t)((n + 3) % 5), 3, (uint32_t)op, (uint32_t)(n & 1), (uint32_t)scale, 0);
                st.chan = (uint8_t)(n & 1);
                st.tex_enable = (uint8_t)(n == 2);
                st.texmap = (uint8_t)(n & 7);
                st.texcoord = (uint8_t)(n & 7);
            }
            s.alpha_compare = 7 << 16 | 7 << 19;
            emit(dir, "acmp_o" + std::to_string(op) + "_s" + std::to_string(scale), s);
        }
    }

    // KONST selectors 0..31 in the colour combiner and in the alpha combiner.
    for (int pass = 0; pass < 2; pass++) {
        GxRenderState s;
        default_swaps(s);
        s.num_tev_stages = 16;
        for (int n = 0; n < 16; n++) {
            GxTevStage& st = s.tev[n];
            const int k = pass == 0 ? n : n + 16;
            st.chan = 0;
            st.tex_enable = (uint8_t)(n == 15);
            st.texmap = 0;
            st.texcoord = 0;
            if (pass == 0) {
                st.color_env = color_env(14, 14, 14, 14, 0, 0, 1, 0, 0);
                st.alpha_env = alpha_env(6, 6, 6, 6, 0, 0, 1, 0, 0);
                st.konst_color = (uint8_t)k;
                st.konst_alpha = (uint8_t)k;
            } else {
                st.color_env = color_env(14, 14, 14, 14, 2, 0, 0, 1, 0);
                st.alpha_env = alpha_env(6, 6, 6, 6, 2, 1, 0, 1, 0);
                st.konst_color = (uint8_t)((k + 7) % 32);
                st.konst_alpha = (uint8_t)k;
            }
        }
        emit(dir, "konst" + std::to_string(pass), s);
    }

    // Swap tables: each stage rasterises a different channel through its table
    // and samples a texture with a different table.
    {
        GxRenderState s;
        s.num_tev_stages = 8;
        for (int t = 0; t < 4; t++) {
            const uint8_t tables[4][4] = {{0, 1, 2, 3}, {3, 2, 1, 0}, {2, 0, 3, 1}, {1, 3, 0, 2}};
            for (int k = 0; k < 4; k++) s.swaps[t][k] = tables[t][k];
        }
        for (int n = 0; n < 8; n++) {
            GxTevStage& st = s.tev[n];
            st.color_env = color_env(10, 8, 0, 9, 0, 0, 1, 0, (uint32_t)(n & 3));
            st.alpha_env = alpha_env(5, 0, 4, 5, 0, 0, 1, 0, (uint32_t)(n & 3));
            // Raster reads swap table (ae & 3), texture reads (ae >> 2) & 3.
            if (n < 4) st.alpha_env = (st.alpha_env & ~3u) | (uint32_t)n;                // raster tables 0..3
            else st.alpha_env = (st.alpha_env & ~(3u << 2)) | ((uint32_t)(n - 4) << 2);  // texture tables 0..3
            st.chan = (uint8_t)(n & 1);
            st.tex_enable = 1;
            st.texmap = (uint8_t)(n & 7);
            st.texcoord = (uint8_t)(n & 7);
        }
        emit(dir, "swaps", s);
    }

    // Alpha test: compare modes 0..7 and logic 0..3 (always-pass, fail, and
    // mixed). Also the alpha test after a stage that writes PREV alpha.
    {
        const uint32_t comps[][3] = {{0, 6, 0}, {1, 2, 1}, {3, 4, 2}, {5, 6, 3},
                                     {4, 7, 0}, {7, 7, 1}, {7, 7, 2}, {7, 7, 3}};
        for (int i = 0; i < 8; i++) {
            GxRenderState s;
            default_swaps(s);
            s.num_tev_stages = 1;
            s.tev[0] = passthrough_stage(0);
            s.alpha_compare = 0x80u | 0x10u << 8 | comps[i][0] << 16 | comps[i][1] << 19 | comps[i][2] << 22;
            emit(dir, "atest" + std::to_string(i), s);
        }
    }

    // Empty stage list: the shader must still clamp PREV (and apply the alpha test).
    {
        GxRenderState s;
        default_swaps(s);
        s.num_tev_stages = 0;
        s.alpha_compare = 4 << 16 | 7 << 19;
        emit(dir, "nostages", s);
    }

    // Vertex shaders for 0..8 texture coordinate sets.
    for (int n = 0; n <= 8; n++) write(dir, "vert_" + std::to_string(n) + ".glsl", tev_glsl_vert(n));

    if (g_fail != 0) {
        std::fprintf(stderr, "tev-selftest: %d contract checks failed\n", g_fail);
        return 1;
    }
    std::printf("tev-selftest: %d shaders written to %s, contract checks ok\n", g_count, dir.c_str());
    return 0;
}
