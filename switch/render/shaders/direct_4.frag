#version 460
// Specialised four-stage TEV shader: the same formula as fepor_tev5.frag
// without the last multiply stage. Selected only for the exact TEV state
// checked in is_tev4() in render_dk.cpp.
layout(location = 0) in vec4 v_col0;
layout(location = 2) in vec3 v_uv0;
layout(location = 3) in vec3 v_uv1;
layout(location = 4) in vec3 v_uv2;
layout(location = 5) in vec3 v_uv3;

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

void main()
{
    const vec4 ras = v_col0;
    const vec4 t0 = texture(tex0, (v_uv0.xy / v_uv0.z) * S.texscale[0].xy);
    const vec4 t1 = texture(tex1, (v_uv1.xy / v_uv1.z) * S.texscale[1].xy);
    const vec4 t2 = texture(tex2, (v_uv2.xy / v_uv2.z) * S.texscale[2].xy);
    const vec4 t3 = texture(tex3, (v_uv3.xy / v_uv3.z) * S.texscale[3].xy);
    const vec3 rg1 = clamp(t0.rgb * ras.rgb, 0.0, 1.0);
    const vec3 rg2 = clamp(t1.rgb * ras.rgb, 0.0, 1.0);
    vec3 rgb = clamp(rg1 + (rg2 - rg1) * t2.rgb, 0.0, 1.0);
    rgb = clamp(rgb * t3.rgb, 0.0, 1.0);
    const float a = clamp(S.factors.y, 0.0, 1.0);
    outColor = clamp(vec4(rgb, a), 0.0, 1.0);
}
