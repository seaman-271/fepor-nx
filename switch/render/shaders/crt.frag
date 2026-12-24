#version 460
// The finished picture as on a tube television. Only runs when it is chosen.
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D picture;  // the screen's pixels, in its top left corner

layout(std140, binding = 0) uniform CrtU
{
    vec4 size;  // x, y: the screen in pixels, z, w: 1 / the size of the image
    vec4 how;   // x: pixels from one scanline to the next, y: 1 / the same, z: how far light spreads, w: how far the edges fade, in pixels
    vec4 edge;  // of the picture in pixels: left, top, right, bottom
} C;

vec3 light(vec2 p)
{
    const vec3 c = textureLod(picture, clamp(p, vec2(0.5), C.size.xy - 0.5) * C.size.zw, 0.0).rgb;
    return c * c;  // close to linear light
}

void main()
{
    const vec2 p = gl_FragCoord.xy;
    const float far = C.how.z;

    // The first row of pixels of every line is the gap, the others are lit. The beam leans towards the middle.
    const float top = floor(p.y * C.how.y) * C.how.x;
    const float row = p.y - 0.5 - top;                                 // 0: the gap
    const float away = min(row, C.how.x - row) * C.how.y;              // from the gap, 0 to 0.5
    const vec2 at = vec2(p.x, mix(p.y, top + 0.5 + C.how.x * 0.5, 0.3));
    vec3 c = light(at) * 0.5 + (light(at - vec2(far * 0.35, 0.0)) + light(at + vec2(far * 0.35, 0.0))) * 0.25;

    // Light that spreads in the glass: a glow around everything bright.
    vec3 glow = light(p + vec2(far, far * 0.6)) + light(p + vec2(-far * 0.6, far)) + light(p + vec2(-far, -far * 0.6)) +
                light(p + vec2(far * 0.6, -far));
    glow += (light(p + vec2(far * 2.8, 0.0)) + light(p - vec2(far * 2.8, 0.0)) + light(p + vec2(0.0, far * 2.8)) +
             light(p - vec2(0.0, far * 2.8))) * 0.6;
    glow *= 1.0 / 6.4;

    // Scanlines only take light away, a little less where the picture is bright.
    const vec3 gap = mix(vec3(0.20), vec3(0.36), sqrt(c));
    c *= mix(gap, vec3(1.0), smoothstep(0.0, 0.36, away));

    // Towards the edges the picture loses its focus and goes dark, soonest in the corners.
    const vec2 inside = min(p - C.edge.xy, C.edge.zw - p);
    const vec2 dark = 1.0 - clamp(inside / vec2(C.how.w, C.how.w * 0.8) - 0.04, 0.0, 1.0);
    const float shown = (1.0 - dark.x * dark.x) * (1.0 - dark.y * dark.y);
    c = mix(glow * 0.8, c, shown);
    outColor = vec4(sqrt(min(c, vec3(1.0))) * shown, 1.0);
}
