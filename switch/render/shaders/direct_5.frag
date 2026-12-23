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

layout(std140, binding = 0) uniform DirectState
{
    vec4 texscale[5];
    vec4 factors; // alpha 0, alpha 2, alpha reference, reserved
} S;

layout(binding = 0) uniform sampler2D tex0;
layout(binding = 1) uniform sampler2D tex1;
layout(binding = 2) uniform sampler2D tex2;
layout(binding = 3) uniform sampler2D tex3;
layout(binding = 4) uniform sampler2D tex4;

void main()
{
    const vec4 ras = v_col0;
    const vec4 t0 = texture(tex0, (v_uv0.xy / v_uv0.z) * S.texscale[0].xy);
    const vec4 t1 = texture(tex1, (v_uv1.xy / v_uv1.z) * S.texscale[1].xy);
    const vec4 t2 = texture(tex2, (v_uv2.xy / v_uv2.z) * S.texscale[2].xy);
    const vec4 t3 = texture(tex3, (v_uv3.xy / v_uv3.z) * S.texscale[3].xy);
    const vec4 t4 = texture(tex4, (v_uv4.xy / v_uv4.z) * S.texscale[4].xy);
    // stage 0 / 1: rg1.rgb = rg2.rgb = clamp(tex.rgb * ras.rgb), alpha 0
    const vec3 rg1 = clamp(t0.rgb * ras.rgb, 0.0, 1.0);
    const vec3 rg2 = clamp(t1.rgb * ras.rgb, 0.0, 1.0);
    // stage 2: rg0.rgb = clamp(rg1 + (rg2 - rg1) * tex2.rgb); rg0.a = clamp(ka2)
    vec3 rgb = clamp(rg1 + (rg2 - rg1) * t2.rgb, 0.0, 1.0);
    // stage 3 / 4: rg0.rgb = clamp(rg0.rgb * tex.rgb), alpha unchanged
    rgb = clamp(rgb * t3.rgb, 0.0, 1.0);
    rgb = clamp(rgb * t4.rgb, 0.0, 1.0);
    const float a = clamp(S.factors.y, 0.0, 1.0);
    // alpha compare 0x00780000: compare0 never, compare1 always, OR -> passes
    outColor = clamp(vec4(rgb, a), 0.0, 1.0);
}
