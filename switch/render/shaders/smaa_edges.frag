#version 460
// SMAA, first pass: finds the edges by brightness, and keeps a copy of the
// picture for the last pass. After Jimenez et al., "SMAA: Enhanced Subpixel
// Morphological Antialiasing" (www.iryoku.com/smaa), without the diagonal search.
layout(location = 0) out vec2 outEdges;  // x: towards the left pixel, y: towards the one above
layout(location = 1) out vec4 outColor;

layout(binding = 0) uniform sampler2D efb;

const float kThreshold = 0.08;  // smallest difference that counts as an edge

float luma(ivec2 p) { return dot(texelFetch(efb, max(p, ivec2(0)), 0).rgb, vec3(0.2126, 0.7152, 0.0722)); }

void main()
{
    const ivec2 p = ivec2(gl_FragCoord.xy);
    outColor = texelFetch(efb, p, 0);
    outEdges = vec2(0.0);
    const float here = dot(outColor.rgb, vec3(0.2126, 0.7152, 0.0722));
    const float left = luma(p + ivec2(-1, 0)), above = luma(p + ivec2(0, -1));
    const vec2 delta = abs(vec2(here) - vec2(left, above));
    const vec2 edges = step(vec2(kThreshold), delta);
    if (edges.x + edges.y == 0.0) return;
    // An edge next to one that is twice as strong is not seen.
    const float right = luma(p + ivec2(1, 0)), below = luma(p + ivec2(0, 1));
    const float left2 = luma(p + ivec2(-2, 0)), above2 = luma(p + ivec2(0, -2));
    const vec2 other = max(abs(vec2(here) - vec2(right, below)), abs(vec2(left, above) - vec2(left2, above2)));
    const float strongest = max(max(delta.x, delta.y), max(other.x, other.y));
    outEdges = edges * step(vec2(strongest), 2.0 * delta);
}
