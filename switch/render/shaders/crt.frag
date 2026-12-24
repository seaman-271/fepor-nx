#version 460
// The finished picture as on a tube television. Only runs when it is chosen.
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D picture;  // the screen's pixels, in its top left corner

layout(std140, binding = 0) uniform CrtU
{
    vec4 size;  // x, y: the screen in pixels, z, w: 1 / the size of the image
    vec4 how;   // x: pixels from one scanline to the next, y: 1 with curved glass and phosphor stripes
} C;

vec3 light(vec2 p)
{
    const vec3 c = textureLod(picture, clamp(p, vec2(0.5), C.size.xy - 0.5) * C.size.zw, 0.0).rgb;
    return c * c;  // close to linear light
}

void main()
{
    const bool tube = C.how.y > 0.5;
    vec2 p = gl_FragCoord.xy;
    float glass = 1.0;
    if (tube) {
        vec2 c = p / C.size.xy * 2.0 - 1.0;
        c *= 1.0 + vec2(0.012, 0.022) * c.yx * c.yx;
        const vec2 inside = (1.0 - abs(c)) * C.size.xy * 0.5;  // pixels to the edge of the picture
        glass = clamp(inside.x, 0.0, 1.0) * clamp(inside.y, 0.0, 1.0);
        glass *= 1.0 - 0.10 * dot(c * c, c * c);
        p = (c * 0.5 + 0.5) * C.size.xy;
    }
    // The beam is a little wider than a pixel.
    const float spread = tube ? C.size.y / 1080.0 : 0.0;
    vec3 c = light(p);
    if (tube) c = c * 0.5 + (light(p - vec2(spread, 0.0)) + light(p + vec2(spread, 0.0))) * 0.25;

    // Bright lines are wider than dark ones and nearly close the gap.
    const float along = (fract((gl_FragCoord.y - 0.5) / C.how.x) * C.how.x - (C.how.x - 1.0) * 0.5) / C.how.x;
    const vec3 gap = mix(vec3(0.62), vec3(0.30), sqrt(c));
    c *= (1.0 - gap * smoothstep(0.12, 0.5, abs(along))) * (tube ? 1.30 : 1.18);
    if (tube) {
        const int stripe = int(gl_FragCoord.x) % 3;
        c *= stripe == 0 ? vec3(1.16, 0.92, 0.92) : stripe == 1 ? vec3(0.92, 1.16, 0.92) : vec3(0.92, 0.92, 1.16);
    }
    outColor = vec4(sqrt(min(c, vec3(1.0))) * sqrt(glass), 1.0);
}
