#version 460
// Draws the settings menu texture over the presented frame (alpha blended).
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D tex;

layout(std140, binding = 0) uniform OverU
{
    vec4 dst; // x, y, width, height in screen pixels
} O;

void main()
{
    const vec2 uv = (gl_FragCoord.xy - O.dst.xy) / O.dst.zw;
    outColor = texture(tex, uv);
}
