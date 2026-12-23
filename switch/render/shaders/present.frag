#version 460
// Presents the XFB rectangle of the EFB colour image on the output box with
// one linear texture fetch. Sampling is clamped to the source rectangle so the
// hidden EFB margin never bleeds into the picture edge.
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D efb;

layout(std140, binding = 0) uniform PresU
{
    vec4 src; // x, y, width, height in EFB pixels
    vec4 dst; // x, y, width, height in screen pixels
} P;

void main()
{
    if (all(equal(P.src.zw, P.dst.zw))) {
        ivec2 pixel = ivec2(gl_FragCoord.xy - P.dst.xy + P.src.xy);
        outColor = vec4(texelFetch(efb, pixel, 0).rgb, 1.0);
        return;
    }
    const vec2 uv = (gl_FragCoord.xy - P.dst.xy) / P.dst.zw;
    const vec2 size = P.src.zw;
    const vec2 lo = P.src.xy + 0.5;
    const vec2 hi = P.src.xy + size - 0.5;
    const vec2 p = clamp(P.src.xy + uv * size, lo, hi);
    outColor = vec4(texture(efb, p / vec2(textureSize(efb, 0))).rgb, 1.0);
}
