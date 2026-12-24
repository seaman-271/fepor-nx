#version 460
// SMAA, second pass: follows every edge to both of its ends and looks up how
// much of the pixel lies on the other side of the line (tables: smaa_tables.cpp).
layout(location = 0) out vec4 outWeights;

layout(binding = 0) uniform sampler2D edges;
layout(binding = 1) uniform sampler2D area;
layout(binding = 2) uniform sampler2D ends;

layout(std140, binding = 0) uniform EffectU
{
    vec4 size;  // of the images: x, y in pixels, z, w: 1 / x, 1 / y
} S;

const int kSteps = 8;  // of two pixels each

vec2 edge_at(vec2 p) { return textureLod(edges, p * S.size.zw, 0.0).rg; }

// Between four pixels the filtered value tells which of them are edges. The
// table turns it into the distance that is left to the end of the line.
float rest(vec2 e, int side)
{
    return texelFetch(ends, ivec2(int(e.x * 32.0 + 0.5) + side, int(e.y * 32.0 + 0.5)), 0).r * (255.0 / 127.0);
}

float find_left(vec2 p)
{
    vec2 e = vec2(0.0, 1.0);
    for (int i = 0; i < kSteps && e.y > 0.8281 && e.x == 0.0; i++) {
        e = edge_at(p);
        p.x -= 2.0;
    }
    return p.x + 3.25 - rest(e, 0);
}

float find_right(vec2 p)
{
    vec2 e = vec2(0.0, 1.0);
    for (int i = 0; i < kSteps && e.y > 0.8281 && e.x == 0.0; i++) {
        e = edge_at(p);
        p.x += 2.0;
    }
    return p.x - 3.25 + rest(e, 33);
}

float find_top(vec2 p)
{
    vec2 e = vec2(1.0, 0.0);
    for (int i = 0; i < kSteps && e.x > 0.8281 && e.y == 0.0; i++) {
        e = edge_at(p);
        p.y -= 2.0;
    }
    return p.y + 3.25 - rest(e.yx, 0);
}

float find_bottom(vec2 p)
{
    vec2 e = vec2(1.0, 0.0);
    for (int i = 0; i < kSteps && e.x > 0.8281 && e.y == 0.0; i++) {
        e = edge_at(p);
        p.y += 2.0;
    }
    return p.y - 3.25 + rest(e.yx, 33);
}

vec2 covered(vec2 dist, float e1, float e2)
{
    const vec2 at = 16.0 * floor(4.0 * vec2(e1, e2) + 0.5) + sqrt(dist) + 0.5;
    return textureLod(area, at / 80.0, 0.0).rg;
}

void main()
{
    const vec2 p = gl_FragCoord.xy;
    const vec2 e = texelFetch(edges, ivec2(p), 0).rg;
    outWeights = vec4(0.0);
    if (e.y > 0.0) {
        const float a = find_left(p + vec2(-0.25, -0.125)), b = find_right(p + vec2(1.25, -0.125));
        const vec2 dist = abs(floor(vec2(a, b) - p.x + 0.5));
        outWeights.rg = covered(dist, edge_at(vec2(a, p.y - 0.25)).r, edge_at(vec2(b + 1.0, p.y - 0.25)).r);
    }
    if (e.x > 0.0) {
        const float a = find_top(p + vec2(-0.125, -0.25)), b = find_bottom(p + vec2(-0.125, 1.25));
        const vec2 dist = abs(floor(vec2(a, b) - p.y + 0.5));
        outWeights.ba = covered(dist, edge_at(vec2(p.x - 0.25, a)).g, edge_at(vec2(p.x - 0.25, b + 1.0)).g);
    }
}
