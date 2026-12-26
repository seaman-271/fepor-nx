#version 460
// Generic GameCube TEV combiner: one fragment shader for every TEV state; the
// state comes from the uniform block and the 8 texture maps. The formulas
// follow reference/fepor-recomp/crates/gx/src/tev.rs and the CPU version in
// switch/runtime/src/render.cpp (eval_tev).
//
// Speed notes: the four TEV registers are separate variables (a dynamically
// indexed local array makes Maxwell spill the whole array to local memory),
// swizzle selects are explicit component picks, and the KONST argument for
// every stage is resolved on the CPU into the uniform block (kcol/kalpha), so
// no per-fragment konst decode runs here.
layout(location = 0) in vec4 v_col0;
layout(location = 1) in vec4 v_col1;
layout(location = 2) in vec3 v_uv0;
layout(location = 3) in vec3 v_uv1;
layout(location = 4) in vec3 v_uv2;
layout(location = 5) in vec3 v_uv3;
layout(location = 6) in vec3 v_uv4;
layout(location = 7) in vec3 v_uv5;
layout(location = 8) in vec3 v_uv6;
layout(location = 9) in vec3 v_uv7;

layout(location = 0) out vec4 outColor;

layout(std140, binding = 0) uniform FeporState
{
    vec4 regs[4];     // TEV registers (0..1); the C++ side already divided by 255
    vec4 konst[4];    // KONST colours / 255
    ivec4 meta;       // x = stages, y = alpha compare 0, z = alpha compare 1, w = alpha logic
    ivec4 aref;       // x = reference 0, y = reference 1 (0..255)
    ivec4 cenv[16];   // colour_env of stage n (raw register bits)
    ivec4 aenv[16];   // alpha_env of stage n (raw register bits)
    ivec4 stg[16];    // x = tex_enable | texmap<<1 | texcoord<<4 | chan<<7, y/z = konst, w = fast mode
    ivec4 swaps[4];   // swap table t: component k = source channel of output k (0..3)
    vec4 texscale[8]; // .xy = u/v scale, .z = 1 for an EFB copy, .w = GX wrap modes (s | t<<2)
    vec4 kcol[16];    // stage n: resolved KONST colour argument (.rgb)
    vec4 kalpha[16];  // stage n: resolved KONST alpha argument (.x)
    vec4 canvas;      // .xy = 1 / copy canvas size in pixels (texel centre clamp)
} S;


// UI area resampling. Negative z marks the source dimensions.
// Negative w: a larger picture from the player's folder. Stay inside the original
// texel, as a clear one next to it would shine through. The fraction is half a new texel.
vec2 uiAreaUV(vec2 uv, vec2 sizePx)
{
#ifndef SPEC  // see bind_shaders()
    if (sizePx.y < 0.0) {
        const float inset = fract(-sizePx.y);
        const vec2 size = vec2(sizePx.x, floor(-sizePx.y));
        const vec2 texel = floor(uv * size);
        return clamp(uv * size, texel + inset, texel + 1.0 - inset) / size;
    }
#endif
    vec2 p = uv * sizePx;
    vec2 footprint = clamp(fwidth(p), vec2(0.0001), vec2(1.0));
    vec2 boundary = floor(p + 0.5);
    vec2 center = boundary + clamp((p - boundary) / footprint, vec2(-0.5), vec2(0.5));
    return clamp(center, vec2(0.5), sizePx - vec2(0.5)) / sizePx;
}

layout(binding = 0) uniform sampler2D tex0;
layout(binding = 1) uniform sampler2D tex1;
layout(binding = 2) uniform sampler2D tex2;
layout(binding = 3) uniform sampler2D tex3;
layout(binding = 4) uniform sampler2D tex4;
layout(binding = 5) uniform sampler2D tex5;
layout(binding = 6) uniform sampler2D tex6;
layout(binding = 7) uniform sampler2D tex7;

vec4 rg0, rg1, rg2, rg3;  // the four TEV registers

float pick4(vec4 v, int s)
{
    if (s == 0) return v.x;
    if (s == 1) return v.y;
    if (s == 2) return v.z;
    return v.w;
}

// tools/embed_shaders.py builds specialised copies of this file by
// defining SPEC with the TEV configuration as constants (see render/tev_spec.h):
// kSwaps, SPEC_AC0/SPEC_AC1/SPEC_LOGIC and SPEC_STAGES (one tev_stage() call
// per stage with literal arguments). Every branch on them then folds away.
#ifdef SPEC
#define SWAP_TABLE(t) kSwaps[t]
#define TEX_IS_COPY(flags, ts) (((flags >> 9) & 1) != 0)
#else
#define SWAP_TABLE(t) S.swaps[t]
#define TEX_IS_COPY(flags, ts) (ts.z > 0.5)
#endif

vec4 swizzle4(vec4 v, int table)
{
    ivec4 t = SWAP_TABLE(table & 3);
    return vec4(pick4(v, t.x), pick4(v, t.y), pick4(v, t.z), pick4(v, t.w));
}

vec4 uv_of(int i)
{
    if (i == 0) return vec4(v_uv0, 0.0);
    if (i == 1) return vec4(v_uv1, 0.0);
    if (i == 2) return vec4(v_uv2, 0.0);
    if (i == 3) return vec4(v_uv3, 0.0);
    if (i == 4) return vec4(v_uv4, 0.0);
    if (i == 5) return vec4(v_uv5, 0.0);
    if (i == 6) return vec4(v_uv6, 0.0);
    return vec4(v_uv7, 0.0);
}

vec4 sample_map(int m, vec2 uv)
{
    if (m == 0) return texture(tex0, uv);
    if (m == 1) return texture(tex1, uv);
    if (m == 2) return texture(tex2, uv);
    if (m == 3) return texture(tex3, uv);
    if (m == 4) return texture(tex4, uv);
    if (m == 5) return texture(tex5, uv);
    if (m == 6) return texture(tex6, uv);
    return texture(tex7, uv);
}

float tev_bias(int b)
{
    if (b == 1) return 0.5;
    if (b == 2) return -0.5;
    return 0.0;
}

float tev_scale(int s)
{
    if (s == 1) return 2.0;
    if (s == 2) return 4.0;
    if (s == 3) return 0.5;
    return 1.0;
}

vec3 color_arg(int code, vec4 tex, vec4 ras, vec4 kc)
{
    if (code == 0) return rg0.rgb;
    if (code == 1) return vec3(rg0.a);
    if (code == 2) return rg1.rgb;
    if (code == 3) return vec3(rg1.a);
    if (code == 4) return rg2.rgb;
    if (code == 5) return vec3(rg2.a);
    if (code == 6) return rg3.rgb;
    if (code == 7) return vec3(rg3.a);
    if (code == 8) return tex.rgb;
    if (code == 9) return vec3(tex.a);
    if (code == 10) return ras.rgb;
    if (code == 11) return vec3(ras.a);
    if (code == 12) return vec3(1.0);
    if (code == 13) return vec3(0.5);
    if (code == 14) return kc.rgb;
    return vec3(0.0);
}

float alpha_arg(int code, vec4 tex, vec4 ras, vec4 ka)
{
    if (code == 0) return rg0.a;
    if (code == 1) return rg1.a;
    if (code == 2) return rg2.a;
    if (code == 3) return rg3.a;
    if (code == 4) return tex.a;
    if (code == 5) return ras.a;
    if (code == 6) return ka.x;
    return 0.0;
}

bool alpha_pass(int mode, int aq, int ref)
{
    if (mode == 0) return false;
    if (mode == 1) return aq < ref;
    if (mode == 2) return aq == ref;
    if (mode == 3) return aq <= ref;
    if (mode == 4) return aq > ref;
    if (mode == 5) return aq != ref;
    if (mode == 6) return aq >= ref;
    return true;
}

void tev_stage(int n, int ce, int ae, int flags)
{
    {
        const vec4 kc = S.kcol[n];
        const vec4 ka = S.kalpha[n];

        vec4 tex;
        if ((flags & 1) != 0) {
            const int m = (flags >> 1) & 7;
            const int c = (flags >> 4) & 7;
            const vec3 uv = uv_of(c).xyz;
            const float q = uv.z;
            vec2 uvn = vec2(uv.x / q, uv.y / q);
            const vec4 ts = S.texscale[m];
            vec2 st;
            if (TEX_IS_COPY(flags, ts)) {
                // EFB copy: wrap in the copy's own texel space, then keep the
                // fetch inside the copied rectangle of the fixed canvas.
                const int wp = int(ts.w + 0.5);
                const int ws = wp & 3;
                const int wt = (wp >> 2) & 3;
                if (ws == 1) uvn.x = fract(uvn.x);
                else if (ws == 2) { uvn.x = mod(uvn.x, 2.0); uvn.x = uvn.x > 1.0 ? 2.0 - uvn.x : uvn.x; }
                else uvn.x = clamp(uvn.x, 0.0, 1.0);
                if (wt == 1) uvn.y = fract(uvn.y);
                else if (wt == 2) { uvn.y = mod(uvn.y, 2.0); uvn.y = uvn.y > 1.0 ? 2.0 - uvn.y : uvn.y; }
                else uvn.y = clamp(uvn.y, 0.0, 1.0);
                st = uvn * ts.xy;
                const vec2 hcl = S.canvas.xy * 0.5;
                st = clamp(st, hcl, ts.xy - hcl);
            } else {
                st = uvn * ts.xy;
                if (ts.z < 0.0) st = uiAreaUV(st, vec2(-ts.z, ts.w));
            }
            tex = swizzle4(sample_map(m, st), (ae >> 2) & 3);
        } else {
            tex = vec4(1.0);
        }

        vec4 ras;
        const int chan = (flags >> 7) & 3;
        if (chan == 0) ras = swizzle4(v_col0, ae & 3);
        else if (chan == 1) ras = swizzle4(v_col1, ae & 3);
        else ras = vec4(0.0);

        // colour combiner
        const int cd = ce & 15;
        const int cc = (ce >> 4) & 15;
        const int cb = (ce >> 8) & 15;
        const int ca = (ce >> 12) & 15;
        const int cbias = (ce >> 16) & 3;
        const int cop = (ce >> 18) & 1;
        const int cclamp = (ce >> 19) & 1;
        const int cscale = (ce >> 20) & 3;
        const int cdest = (ce >> 22) & 3;
        const vec3 ia = color_arg(ca, tex, ras, kc);
        const vec3 ib = color_arg(cb, tex, ras, kc);
        const vec3 ic = color_arg(cc, tex, ras, kc);
        const vec3 id = color_arg(cd, tex, ras, kc);
        vec3 cres;
        if (cbias == 3) {
            const bool gt = cop == 0;
            if (cscale == 3) {
                for (int k = 0; k < 3; k++) {
                    const float va = floor(ia[k] * 255.0 + 0.5);
                    const float vb = floor(ib[k] * 255.0 + 0.5);
                    const bool sel = gt ? va > vb : va == vb;
                    cres[k] = id[k] + (sel ? ic[k] : 0.0);
                }
            } else {
                bool cond;
                const float va0 = floor(ia[0] * 255.0 + 0.5);
                const float vb0 = floor(ib[0] * 255.0 + 0.5);
                if (cscale == 0) {
                    cond = gt ? va0 > vb0 : va0 == vb0;
                } else if (cscale == 1) {
                    const float va = floor(ia[1] * 255.0 + 0.5) * 256.0 + va0;
                    const float vb = floor(ib[1] * 255.0 + 0.5) * 256.0 + vb0;
                    cond = gt ? va > vb : va == vb;
                } else {
                    const float va = floor(ia[2] * 255.0 + 0.5) * 65536.0 + floor(ia[1] * 255.0 + 0.5) * 256.0 + va0;
                    const float vb = floor(ib[2] * 255.0 + 0.5) * 65536.0 + floor(ib[1] * 255.0 + 0.5) * 256.0 + vb0;
                    cond = gt ? va > vb : va == vb;
                }
                for (int k = 0; k < 3; k++)
                    cres[k] = id[k] + (cond ? ic[k] : 0.0);
            }
        } else {
            const float sign = cop == 1 ? -1.0 : 1.0;
            const float bias = tev_bias(cbias);
            const float scale = tev_scale(cscale);
            for (int k = 0; k < 3; k++)
                cres[k] = (id[k] + sign * (ia[k] + (ib[k] - ia[k]) * ic[k]) + bias) * scale;
        }
        if (cclamp == 1) {
            cres = clamp(cres, 0.0, 1.0);
        } else {
            cres = clamp(cres, -1024.0 / 255.0, 1023.0 / 255.0);
        }

        // alpha combiner
        const int ad = (ae >> 4) & 7;
        const int ac = (ae >> 7) & 7;
        const int ab = (ae >> 10) & 7;
        const int aa = (ae >> 13) & 7;
        const int abias = (ae >> 16) & 3;
        const int aop = (ae >> 18) & 1;
        const int aclamp = (ae >> 19) & 1;
        const int ascale = (ae >> 20) & 3;
        const int adest = (ae >> 22) & 3;
        const float xa = alpha_arg(aa, tex, ras, ka);
        const float xb = alpha_arg(ab, tex, ras, ka);
        const float xc = alpha_arg(ac, tex, ras, ka);
        const float xd = alpha_arg(ad, tex, ras, ka);
        float ares;
        if (abias == 3) {
            const float va = floor(xa * 255.0 + 0.5);
            const float vb = floor(xb * 255.0 + 0.5);
            const bool sel = aop == 0 ? va > vb : va == vb;
            ares = xd + (sel ? xc : 0.0);
        } else {
            const float sign = aop == 1 ? -1.0 : 1.0;
            ares = (xd + sign * (xa + (xb - xa) * xc) + tev_bias(abias)) * tev_scale(ascale);
        }
        if (aclamp == 1) {
            ares = clamp(ares, 0.0, 1.0);
        } else {
            ares = clamp(ares, -1024.0 / 255.0, 1023.0 / 255.0);
        }

        if (cdest == 0) rg0.rgb = cres;
        else if (cdest == 1) rg1.rgb = cres;
        else if (cdest == 2) rg2.rgb = cres;
        else rg3.rgb = cres;
        if (adest == 0) rg0.a = ares;
        else if (adest == 1) rg1.a = ares;
        else if (adest == 2) rg2.a = ares;
        else rg3.a = ares;
    }
}

void main()
{
    rg0 = S.regs[0];  // already scaled to 0..1 by the renderer
    rg1 = S.regs[1];
    rg2 = S.regs[2];
    rg3 = S.regs[3];

#ifdef SPEC
    SPEC_STAGES
    const int ac0 = SPEC_AC0;
    const int ac1 = SPEC_AC1;
    const int logic = SPEC_LOGIC;
#else
    const int stages = S.meta.x;
    for (int n = 0; n < stages; n++)
        tev_stage(n, S.cenv[n].x, S.aenv[n].x, S.stg[n].x);

    // alpha test: compare 0 / reference 0 and compare 1 / reference 1, combined by the logic op
    const int ac0 = S.meta.y;
    const int ac1 = S.meta.z;
    const int logic = S.meta.w;
#endif
    if (!(ac0 == 7 && ac1 == 7 && logic == 0)) {
        const int aq = int(floor(rg0.a * 255.0 + 0.5));
        const bool t0 = alpha_pass(ac0, aq, S.aref.x);
        const bool t1 = alpha_pass(ac1, aq, S.aref.y);
        bool pass;
        if (logic == 0) pass = t0 && t1;
        else if (logic == 1) pass = t0 || t1;
        else if (logic == 2) pass = t0 != t1;
        else pass = t0 == t1;
        if (!pass) discard;
    }

    outColor = clamp(rg0, 0.0, 1.0);
}
