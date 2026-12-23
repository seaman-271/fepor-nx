#version 460
// Specialised three-stage TEV shader for the shadow-blended model shader:
// stage 0 texture * vertex colour, stage 1 averages it with another
// texture * vertex colour, stage 2 adds half a third texture and subtracts
// stage-2 KONST alpha * that texture's alpha. Alpha test aq > aref.x.
// Selected only for the exact TEV state checked in is_tev3() in render_dk.cpp.
layout(location = 0) in vec4 v_col0;
layout(location = 2) in vec3 v_uv0;
layout(location = 3) in vec3 v_uv1;
layout(location = 4) in vec3 v_uv2;

layout(location = 0) out vec4 outColor;

layout(std140, binding = 0) uniform DirectState
{
    vec4 texscale[5];
    vec4 factors; // alpha 0, alpha 2, alpha reference, reserved
} S;

layout(binding = 0) uniform sampler2D tex0;
layout(binding = 1) uniform sampler2D tex1;
layout(binding = 2) uniform sampler2D tex2;

void main()
{
    const vec4 ras = v_col0;
    const vec4 t0 = texture(tex0, (v_uv0.xy / v_uv0.z) * S.texscale[0].xy);
    const vec4 t1 = texture(tex1, (v_uv1.xy / v_uv1.z) * S.texscale[1].xy);
    const vec4 t2 = texture(tex2, (v_uv2.xy / v_uv2.z) * S.texscale[2].xy);
    // stage 0: rg0.rgb = clamp(tex.rgb * ras.rgb); rg0.a = clamp(kalpha[0].x)
    vec3 rgb = clamp(t0.rgb * ras.rgb, 0.0, 1.0);
    float a = clamp(S.factors.x, 0.0, 1.0);
    // stage 1: rg0.rgb = clamp((rg0.rgb + tex.rgb * ras.rgb) * 0.5), alpha same
    rgb = clamp((rgb + t1.rgb * ras.rgb) * 0.5, 0.0, 1.0);
    // stage 2: rgb = clamp(rgb + tex.rgb * 0.5); a = clamp(a - tex.a * ka2)
    rgb = clamp(rgb + t2.rgb * 0.5, 0.0, 1.0);
    a = clamp(a - t2.a * S.factors.y, 0.0, 1.0);
    const vec4 res = clamp(vec4(rgb, a), 0.0, 1.0);
    // alpha compare 0x00440000: compare0 > aref.x, compare1 never, OR
    const int aq = int(floor(res.a * 255.0 + 0.5));
    if (aq <= int(S.factors.z)) discard;
    outColor = res;
}
