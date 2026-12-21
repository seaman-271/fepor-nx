#version 460
// Specialised two-stage TEV shader for the EFB-copy edge shadow used by the
// unit info / menu transition: stage 0 keeps copy alpha, stage 1 subtracts a
// second slightly offset copy, colour stays black and the result is alpha
// tested. Selected only for the exact TEV state checked in is_shadow_2stage().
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
    ivec4 stg[16];    // .w = fast mode (unused here)
    ivec4 swaps[4];
    vec4 texscale[8];
    vec4 kcol[16];
    vec4 kalpha[16];
    vec4 canvas;
} S;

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
    }
    return m == 0 ? texture(tex0, st) : texture(tex1, st);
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

void main()
{
    const float t0 = sample_map(0, v_uv0).a;
    const float t1 = sample_map(1, v_uv1).a;
    // Same numeric path as the generic shader: no alpha clamp bit in either
    // stage, so keep the wide clamp before the alpha test and the final clamp.
    float ra = clamp(t0 - t1, -1024.0 / 255.0, 1023.0 / 255.0);

    const int ac0 = S.meta.y;
    const int ac1 = S.meta.z;
    const int logic = S.meta.w;
    if (!(ac0 == 7 && ac1 == 7 && logic == 0)) {
        const int aq = int(floor(ra * 255.0 + 0.5));
        const bool p0 = alpha_pass(ac0, aq, S.aref.x);
        const bool p1 = alpha_pass(ac1, aq, S.aref.y);
        bool pass;
        if (logic == 0) pass = p0 && p1;
        else if (logic == 1) pass = p0 || p1;
        else if (logic == 2) pass = p0 != p1;
        else pass = p0 == p1;
        if (!pass) discard;
    }
    outColor = clamp(vec4(0.0, 0.0, 0.0, ra), 0.0, 1.0);
}
