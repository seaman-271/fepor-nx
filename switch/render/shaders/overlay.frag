#version 460
// Draws the settings menu, the battle forecast or a side border over the presented frame (alpha blended).
layout(location = 0) out vec4 outColor;

layout(binding = 0) uniform sampler2D tex;

layout(std140, binding = 0) uniform OverU
{
    vec4 dst; // x, y in screen pixels; z: 1 - opacity; w: fade to black
    vec4 how; // x: 1 when mirrored, dst.x is the right edge then
} O;

void main()
{
    vec2 at = gl_FragCoord.xy - O.dst.xy;
    if (O.how.x > 0.5) at.x = -at.x;
    outColor = texelFetch(tex, ivec2(at), 0);
    outColor.rgb *= 1.0 - O.dst.w;
    outColor.a *= 1.0 - O.dst.z;
}
