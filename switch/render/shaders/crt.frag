#version 460
// The finished picture as on a tube television. Only runs when it is chosen.
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D picture;  // the screen's pixels, in its top left corner

layout(std140, binding = 0) uniform CrtU
{
    vec4 size;  // x, y: the screen in pixels, z, w: 1 / the size of the image
    vec4 how;   // x: pixels from one scanline to the next, y: 1 / the same, z: how far light spreads, w: how far the edges fade, in pixels
    vec4 edge;  // of the picture in pixels: left, top, right, bottom
    vec4 lines; // light left in the gaps, x: of dark and y: of bright pixels, z: stripes, w: blur to the sides. All 0: dark lines
} C;

vec3 light(vec2 p)
{
    const vec3 c = textureLod(picture, clamp(p, vec2(0.5), C.size.xy - 0.5) * C.size.zw, 0.0).rgb;
    return c * c;  // close to linear light
}

// Dark lines, a little less dark where the picture is bright. The first row of pixels of every
// line is the gap, the others are lit.
vec3 dark_lines(vec2 p)
{
    const float top = floor(p.y * C.how.y) * C.how.x;
    const float row = p.y - 0.5 - top;                                 // 0: the gap
    const float away = min(row, C.how.x - row) * C.how.y;              // from the gap, 0 to 0.5
    const vec2 at = vec2(p.x, mix(p.y, top + 0.5 + C.how.x * 0.5, 0.3));  // the beam leans towards the middle
    const vec2 side = vec2(C.how.z * 0.35, 0.0);
    const vec3 c = light(at) * 0.5 + (light(at - side) + light(at + side)) * 0.25;
    return c * mix(mix(vec3(0.20), vec3(0.36), sqrt(c)), vec3(1.0), smoothstep(0.0, 0.36, away));
}

// Lines as bright as the picture without them: what the gaps take, the beam gives back.
vec3 even_lines(vec2 p, vec3 glow)
{
    // The beam's middle lies on a row of pixels, so a line is the same above and below it.
    const float middle = floor(p.y * C.how.y) * C.how.x + floor(C.how.x * 0.5) + 0.5;
    const float beam = 0.5 + 0.5 * cos(6.2831853 * (p.y - middle) * C.how.y);
    const vec2 at = vec2(p.x, mix(p.y, middle, 0.3)), side = vec2(C.how.z * C.lines.w, 0.0);
    vec3 c = light(at) * 0.5 + (light(at - side) + light(at + side)) * 0.25;
    c = c * 0.94 + glow * 0.06;
    const float most = max(max(c.r, c.g), max(c.b, 1e-4));
    const float gap = mix(C.lines.x, C.lines.y, min(most, 1.0));
    // Never past white.
    const float gain = min(2.0 / (gap + 1.0), max(1.0, 1.0 / most));
    c *= mix(gap, 1.0, beam) * gain;
    // The stripes of the tube, where there are enough pixels for them.
    const float stripe = mod(floor(p.x), 3.0);
    return c * (1.0 - C.lines.z * 0.5 + C.lines.z * 1.5 * vec3(stripe == 0.0, stripe == 1.0, stripe == 2.0));
}

void main()
{
    const vec2 p = gl_FragCoord.xy;
    const float far = C.how.z;

    // Light that spreads in the glass: a glow around everything bright.
    vec3 glow = light(p + vec2(far, far * 0.6)) + light(p + vec2(-far * 0.6, far)) + light(p + vec2(-far, -far * 0.6)) +
                light(p + vec2(far * 0.6, -far));
    glow += (light(p + vec2(far * 2.8, 0.0)) + light(p - vec2(far * 2.8, 0.0)) + light(p + vec2(0.0, far * 2.8)) +
             light(p - vec2(0.0, far * 2.8))) * 0.6;
    glow *= 1.0 / 6.4;

    vec3 c = C.lines.y > 0.0 ? even_lines(p, glow) : dark_lines(p);

    // Towards the edges the picture loses its focus and goes dark, soonest in the corners.
    const vec2 inside = min(p - C.edge.xy, C.edge.zw - p);
    const vec2 dark = 1.0 - clamp(inside / vec2(C.how.w, C.how.w * 0.8) - 0.04, 0.0, 1.0);
    const float shown = (1.0 - dark.x * dark.x) * (1.0 - dark.y * dark.y);
    c = mix(glow * 0.8, c, shown);
    outColor = vec4(sqrt(min(c, vec3(1.0))) * shown, 1.0);
}
