#version 460
// Specialised two-stage TEV shader: colour = tex0.rgb * ras.rgb * tex1.rgb,
// alpha = tex0.a * ras.a, alpha test aq >= aref.x. Selected only for the exact
// TEV state checked in is_tev2() in tev_spec.h.
layout(location = 0) in vec4 v_col0;
layout(location = 2) in vec3 v_uv0;
layout(location = 3) in vec3 v_uv1;

layout(location = 0) out vec4 outColor;

layout(std140, binding = 0) uniform FeporState
{
    vec4 regs[4];
    vec4 konst[4];
    ivec4 meta;
    ivec4 aref;
    ivec4 cenv[16];
    ivec4 aenv[16];
    ivec4 stg[16];
    ivec4 swaps[4];
    vec4 texscale[8];
    vec4 kcol[16];
    vec4 kalpha[16];
    vec4 canvas;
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
layout(binding = 1) uniform sampler2D tex1;

vec4 sample_map(int m, vec3 uvw)
{
    const float q = uvw.z;
    vec2 uvn = vec2(uvw.x / q, uvw.y / q);
    const vec4 ts = S.texscale[m];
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
    return m == 0 ? texture(tex0, st) : texture(tex1, st);
}

void main()
{
    const vec4 ras = v_col0;
    const vec4 t0 = sample_map(0, v_uv0);
    const vec4 t1 = sample_map(1, v_uv1);
    // stage 0: rg0.rgb = clamp(tex.rgb * ras.rgb), rg0.a = clamp(tex.a * ras.a)
    vec3 rgb = clamp(t0.rgb * ras.rgb, 0.0, 1.0);
    float a = clamp(t0.a * ras.a, 0.0, 1.0);
    // stage 1: rg0.rgb = clamp(rg0.rgb * tex1.rgb), alpha unchanged
    rgb = clamp(rgb * t1.rgb, 0.0, 1.0);
    a = clamp(a, 0.0, 1.0);
    const vec4 res = clamp(vec4(rgb, a), 0.0, 1.0);
    // alpha compare 0x00460080: compare0 >= aref.x, compare1 never, OR
    const int aq = int(floor(res.a * 255.0 + 0.5));
    if (aq < S.aref.x) discard;
    outColor = res;
}
