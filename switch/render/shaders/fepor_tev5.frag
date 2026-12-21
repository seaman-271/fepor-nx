#version 460
// Specialised five-stage TEV shader for the main 3D model shader (stage 0/1
// texture * vertex colour into rg1/rg2, stage 2 blends them with a mask
// texture and sets alpha from the stage-2 KONST value, stage 3/4 multiply two
// more textures). Selected only for the exact TEV state checked in
// is_tev5() in render_dk.cpp; every operation and clamp is the same as the
// generic shader in fepor.frag for those constants.
layout(location = 0) in vec4 v_col0;
layout(location = 2) in vec3 v_uv0;
layout(location = 3) in vec3 v_uv1;
layout(location = 4) in vec3 v_uv2;
layout(location = 5) in vec3 v_uv3;
layout(location = 6) in vec3 v_uv4;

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

layout(binding = 0) uniform sampler2D tex0;
layout(binding = 1) uniform sampler2D tex1;
layout(binding = 2) uniform sampler2D tex2;
layout(binding = 3) uniform sampler2D tex3;
layout(binding = 4) uniform sampler2D tex4;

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
    }
    if (m == 0) return texture(tex0, st);
    if (m == 1) return texture(tex1, st);
    if (m == 2) return texture(tex2, st);
    if (m == 3) return texture(tex3, st);
    return texture(tex4, st);
}

void main()
{
    const vec4 ras = v_col0;
    const vec4 t0 = sample_map(0, v_uv0);
    const vec4 t1 = sample_map(1, v_uv1);
    const vec4 t2 = sample_map(2, v_uv2);
    const vec4 t3 = sample_map(3, v_uv3);
    const vec4 t4 = sample_map(4, v_uv4);
    // stage 0 / 1: rg1.rgb = rg2.rgb = clamp(tex.rgb * ras.rgb), alpha 0
    const vec3 rg1 = clamp(t0.rgb * ras.rgb, 0.0, 1.0);
    const vec3 rg2 = clamp(t1.rgb * ras.rgb, 0.0, 1.0);
    // stage 2: rg0.rgb = clamp(rg1 + (rg2 - rg1) * tex2.rgb); rg0.a = clamp(ka2)
    vec3 rgb = clamp(rg1 + (rg2 - rg1) * t2.rgb, 0.0, 1.0);
    // stage 3 / 4: rg0.rgb = clamp(rg0.rgb * tex.rgb), alpha unchanged
    rgb = clamp(rgb * t3.rgb, 0.0, 1.0);
    rgb = clamp(rgb * t4.rgb, 0.0, 1.0);
    const float a = clamp(S.kalpha[2].x, 0.0, 1.0);
    // alpha compare 0x00780000: compare0 never, compare1 always, OR -> passes
    outColor = clamp(vec4(rgb, a), 0.0, 1.0);
}
