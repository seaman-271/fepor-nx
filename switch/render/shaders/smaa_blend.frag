#version 460
// SMAA, last pass: mixes the pixels along the edges with their neighbours. All
// others stay exactly as they are.
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D picture;
layout(binding = 1) uniform sampler2D weights;

layout(std140, binding = 0) uniform EffectU
{
    vec4 size;  // see smaa_weights.frag
} S;

void main()
{
    const ivec2 p = ivec2(gl_FragCoord.xy);
    const vec4 own = texelFetch(weights, p, 0);
    const float right = texelFetch(weights, p + ivec2(1, 0), 0).a;
    const float bottom = texelFetch(weights, p + ivec2(0, 1), 0).g;
    const float top = own.r, left = own.b;
    if (right + bottom + top + left < 1e-5) discard;
    const bool sideways = max(right, left) > max(bottom, top);
    const vec2 amount = sideways ? vec2(right, left) : vec2(bottom, top);
    const vec2 dir = sideways ? vec2(1.0, 0.0) : vec2(0.0, 1.0);
    // Halfway between two pixels the texture filter does the mixing.
    const vec3 one = textureLod(picture, (gl_FragCoord.xy + dir * amount.x) * S.size.zw, 0.0).rgb;
    const vec3 two = textureLod(picture, (gl_FragCoord.xy - dir * amount.y) * S.size.zw, 0.0).rgb;
    outColor = vec4((one * amount.x + two * amount.y) / (amount.x + amount.y), 1.0);
}
