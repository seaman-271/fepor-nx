#version 460
// GX copy-texture: copies a rectangle of the EFB colour image, one texel for
// one texel. The EFB and the copy images have the same size. The rectangle is
// written at the top-left corner of the copy image and the draw pass scales the
// u/v of that texture map.
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D efb;

layout(std140, binding = 0) uniform CopyU
{
    ivec4 r; // .x, .y = EFB source corner; .z = 1 for RGB565 (force opaque alpha)
} C;


void main()
{
    const ivec2 p = C.r.xy + ivec2(int(gl_FragCoord.x), int(gl_FragCoord.y));
    vec4 c = texelFetch(efb, p, 0);
    if (C.r.z != 0)
        c.a = 1.0;
    outColor = c;
}
