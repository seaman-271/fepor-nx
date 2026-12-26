#version 460
// Small specialised TEV shader for the most common one-stage UI formulas.
// The renderer picks it only when every field that affects the output matches
// one of the fixed formulas below (see fast_mode_for() in tev_spec.h):
//   1: colour = tex.rgb * ras.rgb, alpha = tex.a * ras.a   (textured, textured alpha)
//   2: colour = ras.rgb,           alpha = ras.a           (solid vertex colour)
//   3: colour = tex.rgb * ras.rgb, alpha = ras.a           (textured fade)
//   4: colour = ras.rgb,           alpha = tex.a * ras.a   (alpha-masked colour)
//   5: colour = ras.rgb,           alpha = KONST alpha     (opaque vertex colour)
// Alpha test, EFB copy wrapping/clamping and blending stay in the shared state.
layout(location = 0) in vec4 v_col0;
layout(location = 2) in vec3 v_uv;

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
    if (sizePx.y < 0.0) {
        const float inset = fract(-sizePx.y);
        const vec2 size = vec2(sizePx.x, floor(-sizePx.y));
        const vec2 texel = floor(uv * size);
        return clamp(uv * size, texel + inset, texel + 1.0 - inset) / size;
    }
    vec2 p = uv * sizePx;
    vec2 footprint = clamp(fwidth(p), vec2(0.0001), vec2(1.0));
    vec2 boundary = floor(p + 0.5);
    vec2 center = boundary + clamp((p - boundary) / footprint, vec2(-0.5), vec2(0.5));
    return clamp(center, vec2(0.5), sizePx - vec2(0.5)) / sizePx;
}

layout(binding = 0) uniform sampler2D tex0;

float alpha_arg_test(int mode, int aq, int ref)
{
    if (mode == 0) return 0.0;
    if (mode == 1) return aq < ref ? 1.0 : 0.0;
    if (mode == 2) return aq == ref ? 1.0 : 0.0;
    if (mode == 3) return aq <= ref ? 1.0 : 0.0;
    if (mode == 4) return aq > ref ? 1.0 : 0.0;
    if (mode == 5) return aq != ref ? 1.0 : 0.0;
    if (mode == 6) return aq >= ref ? 1.0 : 0.0;
    return 1.0;
}

vec4 sample0(vec3 uvw)
{
    const float q = uvw.z;
    vec2 uvn = vec2(uvw.x / q, uvw.y / q);
    const vec4 ts = S.texscale[0];
    vec2 st;
    if (ts.z > 0.5) {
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
    return texture(tex0, st);
}

void main()
{
    const int mode = S.stg[0].w;
    const vec4 ras = v_col0;
    vec4 tex = vec4(1.0);
    if (mode == 1 || mode == 3 || mode == 4)
        tex = sample0(v_uv);

    vec3 rgb;
    float a;
    if (mode == 1 || mode == 3) {
        rgb = tex.rgb * ras.rgb;
        a = (mode == 1) ? tex.a * ras.a : ras.a;
    } else if (mode == 4) {
        rgb = ras.rgb;
        a = tex.a * ras.a;
    } else if (mode == 2) {
        rgb = ras.rgb;
        a = ras.a;
    } else {
        rgb = ras.rgb;
        a = S.kalpha[0].x;
    }
    const vec4 res = clamp(vec4(rgb, a), 0.0, 1.0);

    const int ac0 = S.meta.y;
    const int ac1 = S.meta.z;
    const int logic = S.meta.w;
    if (!(ac0 == 7 && ac1 == 7 && logic == 0)) {
        const int aq = int(floor(res.a * 255.0 + 0.5));
        const bool t0 = alpha_arg_test(ac0, aq, S.aref.x) > 0.5;
        const bool t1 = alpha_arg_test(ac1, aq, S.aref.y) > 0.5;
        bool pass;
        if (logic == 0) pass = t0 && t1;
        else if (logic == 1) pass = t0 || t1;
        else if (logic == 2) pass = t0 != t1;
        else pass = t0 == t1;
        if (!pass) discard;
    }
    outColor = res;
}
