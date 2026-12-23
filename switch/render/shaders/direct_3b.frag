#version 460
// V12: specialised three-stage TEV shader for the map overlay draws that used
// the generic fepor.frag (about 50 ns per pixel there):
//   stage 0: rgb = tex0.rgb * ras.rgb, a = tex0.a * ras.a
//   stage 1: rgb unchanged,            a = a - KONST alpha(1) * tex1.a
//   stage 2: rgb = rgb * tex2.rgb,     a unchanged
// Alpha compare 0x00440000 (a > aref.x, compare 1 never, OR). Selected only for
// the exact TEV state checked in is_tev3b() in render_dk.cpp.
layout(location = 0) in vec4 v_col0;
layout(location = 2) in vec3 v_uv0;
layout(location = 3) in vec3 v_uv1;
layout(location = 4) in vec3 v_uv2;

layout(location = 0) out vec4 outColor;

layout(std140, binding = 0) uniform DirectState
{
    vec4 texscale[5];
    vec4 factors; // KONST alpha of stage 1, reserved, alpha reference, reserved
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
    vec3 rgb = clamp(t0.rgb * ras.rgb, 0.0, 1.0);
    float a = clamp(t0.a * ras.a, 0.0, 1.0);
    a = clamp(a - S.factors.x * t1.a, 0.0, 1.0);
    rgb = clamp(rgb * t2.rgb, 0.0, 1.0);
    const int aq = int(floor(a * 255.0 + 0.5));
    if (aq <= int(S.factors.z)) discard;
    outColor = vec4(rgb, a);
}
