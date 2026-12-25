// SPDX-License-Identifier: GPL-2.0-or-later
// TEV shader specialisation key, shared by the Switch renderer and the PC
// queue test (which collects the keys the game uses, see FEPOR_SPEC_OUT).
//
// The generic shaders (fepor.frag / fepor1.frag / fepor_fast.frag) branch on
// the TEV configuration read from the uniform block. On Maxwell those branches
// are uniform but the compiler still emits (and the GPU runs) most of them:
// the 1-stage generic shader costs ~18 ns per pixel and the multi-stage one
// ~30, against ~0.4 for a plain textured draw. A specialised shader is the
// same fepor.frag source with this key's fields as compile-time constants
// (tools/embed_shaders.py), so only the arithmetic of this configuration is
// left; colours, KONST values, alpha references and texture scales stay in the
// uniform block exactly as before.
#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>

#include "fepor/rt.h"

namespace fepor_spec {

using fepor::rt::GxRenderState;
using fepor::rt::GxTevStage;

// Identity swap table 0: every specialised shader below uses v_col0 straight
// and expects the default channel order for texture samples.
inline bool swap0_identity(const GxRenderState& st) {
    return st.swaps[0][0] == 0 && st.swaps[0][1] == 1 && st.swaps[0][2] == 2 && st.swaps[0][3] == 3;
}

// Pick the small one-stage shader for the exact TEV states that cover almost
// all 2D UI draws. Returns 0 when the generic one-stage shader must run.
inline uint32_t fast_mode_for(const GxRenderState& st) {
    const GxTevStage& t = st.tev[0];
    if ((t.chan & 3) != 0) return 0;
    if ((t.alpha_env & 0x0F) != 0 || !swap0_identity(st)) return 0;
    const uint32_t ce = t.color_env, ae = t.alpha_env;
    const bool ce_prod = ce == 0x0008f8af || ce == 0x0008fa8f;  // tex.rgb * ras.rgb
    const bool ce_ras = ce == 0x0008fffa;                       // ras.rgb
    const bool ae_texras = ae == 0x0008f2f0;                    // tex.a * ras.a
    const bool ae_ras = ae == 0x0008ffd0;                       // ras.a
    const bool ae_ka = ae == 0x0008ffe0;                        // KONST alpha
    if (t.tex_enable) {
        if (ce_prod && ae_texras) return 1;
        if (ce_prod && ae_ras) return 3;
        if (ce_ras && ae_texras) return 4;
        return 0;
    }
    if (ce_ras && ae_ras) return 2;
    if (ce_ras && ae_ka) return 5;
    return 0;
}

// Two-stage EFB-copy edge shadow: black colour, alpha = copy0.a - copy1.a.
inline bool is_shadow_2stage(const GxRenderState& st) {
    const GxTevStage& a = st.tev[0];
    const GxTevStage& b = st.tev[1];
    return a.color_env == 0x0008ffff && a.alpha_env == 0x00009ff0 && b.color_env == 0x0008fff0 &&
           b.alpha_env == 0x00049f80 && a.tex_enable && b.tex_enable && (a.texmap & 7) == 0 && (b.texmap & 7) == 1 &&
           (a.texcoord & 7) == 0 && (b.texcoord & 7) == 1 && ((a.alpha_env & 0x0F) == 0) &&
           ((b.alpha_env & 0x0F) == 0) && swap0_identity(st);
}

// Exact TEV stage descriptor check for the specialised multi-stage shaders:
// texture enabled, identity texture/raster swizzle (alpha_env bits 0..3 = 0),
// vertex colour channel 0, fixed texture map and coordinate set.
inline bool tev_stage_is(const GxTevStage& t, uint32_t ce, uint32_t ae, uint32_t map, uint32_t tc) {
    return t.color_env == ce && t.alpha_env == ae && t.tex_enable && (t.texmap & 7) == map && (t.texcoord & 7) == tc &&
           (t.chan & 3) == 0 && (t.alpha_env & 0x0F) == 0;
}

// The four multi-stage TEV states that dominate 3D scene draws (a TEV state
// histogram of a full prologue/battle run shows them at ~98% of all
// multi-stage draws). Each specialised shader in shaders/fepor_tev*.frag must
// match the generic shader in fepor.frag for exactly these constants.
inline bool is_tev5(const GxRenderState& st) {
    return st.alpha_compare == 0x00780000 && swap0_identity(st) &&
           tev_stage_is(st.tev[0], 0x0048f8af, 0x0048fff0, 0, 0) &&
           tev_stage_is(st.tev[1], 0x0088f8af, 0x0088fff0, 1, 1) &&
           tev_stage_is(st.tev[2], 0x0008248f, 0x0008ffe0, 2, 2) &&
           tev_stage_is(st.tev[3], 0x0008f08f, 0x0008ff80, 3, 3) &&
           tev_stage_is(st.tev[4], 0x0008f08f, 0x000cff80, 4, 4);
}
inline bool is_tev4(const GxRenderState& st) {
    return st.alpha_compare == 0x00780000 && swap0_identity(st) &&
           tev_stage_is(st.tev[0], 0x0048f8af, 0x0048fff0, 0, 0) &&
           tev_stage_is(st.tev[1], 0x0088f8af, 0x0088fff0, 1, 1) &&
           tev_stage_is(st.tev[2], 0x0008248f, 0x0008ffe0, 2, 2) &&
           tev_stage_is(st.tev[3], 0x0008f08f, 0x0008ff80, 3, 3);
}
inline bool is_tev3(const GxRenderState& st) {
    return st.alpha_compare == 0x00440000 && swap0_identity(st) &&
           tev_stage_is(st.tev[0], 0x0008f8af, 0x0008ffe0, 0, 0) &&
           tev_stage_is(st.tev[1], 0x0038f8a0, 0x0008ff80, 1, 1) &&
           tev_stage_is(st.tev[2], 0x0008f8d0, 0x000cf300, 2, 2);
}
// 0x00780000 (compare 0 never OR compare 1 always) always passes; the
// shaders test aq >= aref.x with aref.x = 0 for it, which also always passes.
inline bool is_tev2(const GxRenderState& st) {
    return (st.alpha_compare == 0x00460080 || st.alpha_compare == 0x00780000) && swap0_identity(st) &&
           tev_stage_is(st.tev[0], 0x0008f8af, 0x0008f2f0, 0, 0) &&
           tev_stage_is(st.tev[1], 0x0008f08f, 0x000cff80, 1, 1);
}

// Map overlay state (see shaders/direct_3b.frag). Direct path only.
inline bool is_tev3b(const GxRenderState& st) {
    return st.alpha_compare == 0x00440000 && swap0_identity(st) &&
           tev_stage_is(st.tev[0], 0x0008f8af, 0x0008f2f0, 0, 0) &&
           tev_stage_is(st.tev[1], 0x000cfff0, 0x000cfa00, 1, 1) &&
           tev_stage_is(st.tev[2], 0x0008f08f, 0x000cff80, 2, 2);
}

// Draws the renderer sends to a generic shader (fepor_fast / fepor1 / fepor)
// when it does not take the map direct path: every 1-stage draw, and the
// multi-stage draws without a dedicated shader (tev3b included, since it is
// generic off the direct path).
inline bool spec_candidate(const GxRenderState& st) {
    const uint32_t stages = std::min<uint32_t>(st.num_tev_stages, 16);
    if (stages == 0) return false;
    if (stages == 1) return true;
    if (stages == 2 && is_shadow_2stage(st)) return false;
    if (swap0_identity(st) && ((stages == 5 && is_tev5(st)) || (stages == 4 && is_tev4(st)) ||
                               (stages == 3 && is_tev3(st)) || (stages == 2 && is_tev2(st))))
        return false;
    return true;
}

// Canonical key words:
//   w[0]   stages | one<<5 | alpha compare 0<<8 | compare 1<<11 | logic<<14
//   w[1]   swap tables, 2 bits per entry (table t, component k at bit (t*4+k)*2);
//          tables no stage reads are zero
//   w[2+3n] colour_env, w[3+3n] alpha_env of stage n (both through canonical_env),
//   w[4+3n] tex_enable | texmap<<1 | texcoord<<4 | chan<<7 | copy<<9
// A 1-stage draw samples tex0 with the picked coordinate set at location 2
// (the renderer moves the stage's map and scale to slot 0), so its texmap and
// texcoord are 0 in the key. copy = the map is an EFB copy for this draw.
struct Key {
    uint32_t n = 0;
    uint32_t w[2 + 3 * 16] = {};
    uint64_t hash = 0;
    bool same(const Key& o) const {
        if (n != o.n || hash != o.hash) return false;
        for (uint32_t i = 0; i < n; i++)
            if (w[i] != o.w[i]) return false;
        return true;
    }
};

inline uint64_t key_hash(const uint32_t* w, uint32_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint32_t i = 0; i < n; i++) h = (h ^ w[i]) * 0x100000001b3ull;
    return h;
}

// Alpha test in canonical form, so equivalent tests share one shader: a
// comparison that is constant (0 never, 7 always) is folded into the logic op.
// The variable comparison keeps its slot (it reads its own reference).
// Result (c0, c1, logic): (7,7,0) always passes, (0,0,0) never passes.
inline void canonical_alpha(uint32_t c0, uint32_t c1, uint32_t logic, uint32_t out[3]) {
    auto cst = [](uint32_t c) { return c == 0 ? 0 : c == 7 ? 1 : -1; };
    auto op = [logic](int a, int b) {
        return logic == 0 ? (a & b) : logic == 1 ? (a | b) : logic == 2 ? (a ^ b) : (a ^ b ^ 1);
    };
    // inverse comparison: lt<->ge, eq<->ne, le<->gt
    auto inv = [](uint32_t c) { return 7 - c; };
    const int a = cst(c0), b = cst(c1);
    if (a >= 0 && b >= 0) {
        const uint32_t v = op(a, b) ? 7 : 0;
        out[0] = v;
        out[1] = v;
        out[2] = 0;
        return;
    }
    if (a < 0 && b < 0) {
        out[0] = c0;
        out[1] = c1;
        out[2] = logic;
        return;
    }
    // one constant k, one variable comparison x: result is const, x, or not x
    const int k = a >= 0 ? a : b;
    const uint32_t x = a >= 0 ? c1 : c0;
    const bool xslot1 = a >= 0;
    const int f0 = op(k, 0), f1 = op(k, 1);  // result for x false / x true (op is symmetric)
    uint32_t xc;
    if (f0 == f1) {
        const uint32_t v = f0 ? 7 : 0;
        out[0] = v;
        out[1] = v;
        out[2] = 0;
        return;
    }
    xc = f1 ? x : inv(x);
    out[0] = xslot1 ? 7 : xc;
    out[1] = xslot1 ? xc : 7;
    out[2] = 0;
}

// Settings that compute the same value in the same form, so that they share one shader: d +/- lerp(a, b, c) is
// d when a and b (or a and c) are zero, whatever the sign, and b * c when only a is. zero = the code for 0,
// at = the lowest bit of d, width = bits per argument. tools/embed_shaders.py (canonical_env) does the same.
inline uint32_t canonical_env(uint32_t env, uint32_t zero, uint32_t at, uint32_t width) {
    if (((env >> 16) & 3) == 3) return env;  // a comparison
    uint32_t c = (env >> (at + width)) & zero, b = (env >> (at + 2 * width)) & zero;
    if (((env >> (at + 3 * width)) & zero) != zero) return env;
    if (b == zero || c == zero) {
        b = c = zero;
        env &= ~(1u << 18);
    } else if (b < c) {
        std::swap(b, c);
    }
    const uint32_t mask = zero << (at + width) | zero << (at + 2 * width);
    return (env & ~mask) | c << (at + width) | b << (at + 2 * width);
}

inline void make_key(const GxRenderState& st, uint32_t used_tex, const int32_t efb_tex[8], Key& k) {
    const uint32_t stages = std::min<uint32_t>(st.num_tev_stages, 16);
    const bool one = stages == 1;
    const uint32_t ac = st.alpha_compare;
    uint32_t at[3];
    canonical_alpha((ac >> 16) & 7, (ac >> 19) & 7, (ac >> 22) & 3, at);
    k.w[0] = stages | (one ? 1u << 5 : 0u) | (at[0] << 8) | (at[1] << 11) | (at[2] << 14);
    uint32_t tables = 0;
    for (uint32_t n = 0; n < stages; n++) {
        const GxTevStage& t = st.tev[n];
        const uint32_t m = t.texmap & 7;
        const bool copy = t.tex_enable && ((used_tex >> m) & 1) && efb_tex[m] >= 0;
        const uint32_t map = one ? 0 : m, tc = one ? 0 : (t.texcoord & 7);
        k.w[2 + 3 * n] = canonical_env(t.color_env & 0xFFFFFF, 15, 0, 4);
        k.w[3 + 3 * n] = canonical_env(t.alpha_env & 0xFFFFFF, 7, 4, 3);
        k.w[4 + 3 * n] =
            (t.tex_enable ? 1u : 0u) | (map << 1) | (tc << 4) | ((uint32_t)(t.chan & 3) << 7) | (copy ? 1u << 9 : 0u);
        if ((t.chan & 3) < 2) tables |= 1u << (t.alpha_env & 3);
        if (t.tex_enable) tables |= 1u << ((t.alpha_env >> 2) & 3);
    }
    uint32_t sw = 0;
    for (uint32_t t = 0; t < 4; t++)
        if (tables & (1u << t))
            for (uint32_t c = 0; c < 4; c++) sw |= (uint32_t)(st.swaps[t][c] & 3) << ((t * 4 + c) * 2);
    k.w[1] = sw;
    k.n = 2 + 3 * stages;
    k.hash = key_hash(k.w, k.n);
}

}  // namespace fepor_spec
