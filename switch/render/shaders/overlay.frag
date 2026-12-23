#version 460
// Draws the settings menu texture over the presented frame (alpha blended).
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D tex;

layout(std140, binding = 0) uniform OverU
{
    vec4 dst; // x, y in screen pixels
} O;

void main()
{
    outColor = texelFetch(tex, ivec2(gl_FragCoord.xy - O.dst.xy), 0);
}
