#version 460
// Specialised two-stage TEV shader: colour = tex0.rgb * ras.rgb * tex1.rgb,
// alpha = tex0.a * ras.a, alpha test aq >= aref.x. Selected only for the exact
// TEV state checked in is_tev2() in render_dk.cpp.
layout(location = 0) in vec4 v_col0;
layout(location = 2) in vec3 v_uv0;
layout(location = 3) in vec3 v_uv1;

layout(location = 0) out vec4 outColor;

layout(std140, binding = 0) uniform DirectState
{
    vec4 texscale[5];
    vec4 factors; // alpha 0, alpha 2, alpha reference, reserved
} S;


// UI area resampling. Negative z marks the source dimensions.
layout(binding = 0) uniform sampler2D tex0;
layout(binding = 1) uniform sampler2D tex1;

void main()
{
    const vec4 ras = v_col0;
    const vec4 t0 = texture(tex0, (v_uv0.xy / v_uv0.z) * S.texscale[0].xy);
    const vec4 t1 = texture(tex1, (v_uv1.xy / v_uv1.z) * S.texscale[1].xy);
    // stage 0: rg0.rgb = clamp(tex.rgb * ras.rgb), rg0.a = clamp(tex.a * ras.a)
    vec3 rgb = clamp(t0.rgb * ras.rgb, 0.0, 1.0);
    float a = clamp(t0.a * ras.a, 0.0, 1.0);
    // stage 1: rg0.rgb = clamp(rg0.rgb * tex1.rgb), alpha unchanged
    rgb = clamp(rgb * t1.rgb, 0.0, 1.0);
    a = clamp(a, 0.0, 1.0);
    const vec4 res = clamp(vec4(rgb, a), 0.0, 1.0);
    // alpha compare 0x00460080: compare0 >= aref.x, compare1 never, OR
    const int aq = int(floor(res.a * 255.0 + 0.5));
    if (aq < int(S.factors.z)) discard;
    outColor = res;
}
